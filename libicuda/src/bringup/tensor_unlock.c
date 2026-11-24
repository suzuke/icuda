// Tensor-core speed unlock for GA10x (Ampere) via the V67 SEC2 exploit.
//
// The consumer RTX fuse bits throttle FP16/BF16/TF32 tensor throughput to half speed.
// This module fires the hash-pinned 570.144 booter_load on SEC2 with a crafted V67 payload as the
// WprMeta signature, overflowing the booter's DMEM stack and executing a ROP chain that
// writes FEAT_OVR_PLM to 0xFFFFFFFF at L3 privilege.  Once the PLM is open the host can
// write SS0/SS1 to override the fuse throttle.
//
// SPDX-License-Identifier: GPL-2.0-only
// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/tensor_unlock.c; behavioural port of
// physicsdolphin/nv-uefi-unlocker (GPL-2.0-only), adapted for icuda's transport.
#include "tensor_unlock.h"
#include "tensor_unlock_state.h"
#include "tinynv_internal.h"
#include "flcn.h"
#include "gsp.h"
#include "nv_regs.h"
#include "nv_structs.h"
#include "mmu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void tu_usleep(int us) {
  struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (us % 1000000) * 1000L };
  nanosleep(&ts, NULL);
}

#define FLD(reg, f) ((uint32_t)(((1ull << (reg##_##f##_HI - reg##_##f##_LO + 1)) - 1) << reg##_##f##_LO))

// ---- FEAT / speed-select registers (undocumented, from nv-uefi-unlocker) ----
#define FEAT_OVR_PLM    0x00823804u
#define FEAT_READOUT_1  0x00823818u
#define FEAT_SS0        0x0082381cu
#define FEAT_SS1        0x00823820u
#define SS0_UNLOCK      0x88888888u
#define SS1_UNLOCK      0x00000008u

// ---- V67 payload (from nv-uefi-unlocker payload.rs PATCHED_WORDS_GA102, GPL-2.0) ----
#define V67_SIZE  0xFA00u

static const struct { uint32_t off, val; } v67_patches[] = {
  {0x1100, 0x00000007},
  {0xF948, 0xFFFFFFFF},
  {0xF950, 0x00000D44},
  {0xF960, 0x00823804},
  {0xF968, 0x00001FCE},
  {0xF974, 0x00000000},
  {0xF97C, 0x00001101},
  {0xF980, 0x000084C8},
  {0xF984, 0x00008E18},
  {0xF98C, 0x000084C8},
  {0xF990, 0x00000000},
  {0xF998, 0x00001FCE},
  {0xF9A4, 0x0000FFBC},
  {0xF9AC, 0x00005789},
  {0xF9BC, 0x00000D44},
  {0xF9CC, 0x00000003},
  {0xF9D4, 0x00001FCE},
  {0xF9E8, 0x00000D52},
  {0xF9EC, 0x000081EE},
};

static void build_v67(uint8_t *buf) {
  uint32_t fill = 0x0000019Cu;
  for (size_t i = 0; i < V67_SIZE; i += 4)
    memcpy(buf + i, &fill, 4);
  for (size_t i = 0; i < sizeof(v67_patches)/sizeof(v67_patches[0]); i++) {
    uint32_t v = v67_patches[i].val;
    memcpy(buf + v67_patches[i].off, &v, 4);
  }
}

// The hash-pinned booter_load-570.144.bin prepared by flcn_init_sw has the
// same 60,416-byte GA102 image and 768-byte signature table as the 610.43.03
// BTL1 bundle formerly used here. Both are NVIDIA containers for the same
// signed SEC2 code. See docs/research/booter-570-vs-610.md.
#define STOCK_SIG_OFFSET 35344u
#define STOCK_SIG_DMEM 16u   // signature patch location 35344 - DMEM base 35328
#define STOCK_SIG_TABLE_OFFSET 60u
#define STOCK_SIG_BYTES 384u
#define STOCK_SIG_COUNT 2u
#define BOOTER_UCODE_ID 3u
#define BOOTER_ENGINE_ID 1u

static int boot_image_ready(const tinynv_booter_t *b) {
  if (!b->fw.data || b->fw.size != 61304u ||
      b->image.paddr == TINYNV_BAD_ADDR || b->image.size < 60416u ||
      b->code_off != 256u || b->code_sz != 35072u ||
      b->data_off != 35328u || b->data_sz != 25088u)
    return tinynv_fail("tensor_unlock: the staged GA102 booter has unexpected geometry");
  return 0;
}

// Match macuda's fuse-selected stock signature using the identical table in
// the pinned 570.144 container. flcn_init_sw initially stages slot 0.
static int select_stock_signature(tinynv_gpu_t *g) {
  tinynv_dev_t *d = &g->dev;
  tinynv_booter_t *b = &g->flcn.booter;
  uint32_t raw = tinynv_rd32(d, 0x00824140u + (BOOTER_UCODE_ID - 1u) * 4u);
  if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost reading the booter fuse");
  uint32_t ver = 0;
  for (uint32_t bits = raw; bits; bits >>= 1) ver++;
  // bit-length of raw; only 0..1 valid for the 2-slot signature table
  if (ver >= STOCK_SIG_COUNT)
    return tinynv_fail("tensor_unlock: booter fuse version %u is outside the signature table", ver);
  uint32_t idx = STOCK_SIG_COUNT - 1u - ver;
  const uint8_t *sig = b->fw.data + STOCK_SIG_TABLE_OFFSET + idx * STOCK_SIG_BYTES;
  nv_wr_block(&b->image.view, STOCK_SIG_OFFSET, sig, STOCK_SIG_BYTES);
  if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost staging the booter signature");
  uint8_t readback[STOCK_SIG_BYTES];
  nv_rd_block(&b->image.view, STOCK_SIG_OFFSET, readback, sizeof readback);
  if (nv_dead(d->pci) || memcmp(readback, sig, sizeof readback))
    return tinynv_fail("tensor_unlock: staged booter signature did not read back");
  fprintf(stderr, "libtinynv: tensor_unlock: fuse_raw %#x, fuse_ver %u, sig_idx %u/%u\n",
          raw, ver, idx, STOCK_SIG_COUNT);
  return 0;
}

// Fire the already staged 570.144 booter on SEC2 with V67 as the WprMeta signature,
// then poll FEAT_OVR_PLM for the flip.  Returns 0 if PLM opened, -1 otherwise.
static int fire_v67(tinynv_gpu_t *g, tinynv_bootmem_t *meta_mem) {
  tinynv_dev_t *d = &g->dev;
  uint64_t sec2 = g->flcn.sec2;

  // flcn_init_sw already staged the signed image in VRAM. Keep it and the
  // payload/meta buffers until reset or bus-master quiesce after SEC2 starts.
  tinynv_booter_t *booter = &g->flcn.booter;
  if (boot_image_ready(booter)) return -1;
  tinynv_bootmem_t *img_mem = &booter->image;
  g->tensor.pending = 1;

  // load the booter into SEC2 exactly as flcn_execute_hs does
  if (tinynv_flcn_reset(g, sec2, 0)) goto fail_img;
  tinynv_flcn_disable_ctx_req(d, sec2);

  // aperture 0 = VRAM, physical addressing
  uint32_t transcfg = tinynv_rd32(d, sec2 + NV_PFALCON_FBIF_TRANSCFG(0));
  transcfg &= ~(FLD(NV_PFALCON_FBIF_TRANSCFG, TARGET) | FLD(NV_PFALCON_FBIF_TRANSCFG, MEM_TYPE));
  transcfg |= NV_SET(NV_PFALCON_FBIF_TRANSCFG, TARGET, 0) |
              NV_SET(NV_PFALCON_FBIF_TRANSCFG, MEM_TYPE, NV_PFALCON_FBIF_TRANSCFG_MEM_TYPE_PHYSICAL);
  tinynv_wr32(d, sec2 + NV_PFALCON_FBIF_TRANSCFG(0), transcfg);

  // IMEM: secure code — mirrors flcn_dma(d, sec2, cmd, dest=0, mem_off=code_off, src=img_paddr, size=code_sz)
  // DMATRFBASE = image base address >> 8;  DMATRFFBOFFS = code_off + done  (source offset in VRAM from base)
  // DMATRFMOFFS = 0 + done  (destination in falcon IMEM)
  uint32_t cmd = NV_SET(NV_PFALCON_FALCON_DMATRFCMD, WRITE, 0) |
                 NV_SET(NV_PFALCON_FALCON_DMATRFCMD, SIZE, NV_PFALCON_FALCON_DMATRFCMD_SIZE_256B) |
                 NV_SET(NV_PFALCON_FALCON_DMATRFCMD, CTXDMA, 0) |
                 NV_SET(NV_PFALCON_FALCON_DMATRFCMD, IMEM, 1) | NV_SET(NV_PFALCON_FALCON_DMATRFCMD, SEC, 1);
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFBASE, (uint32_t)(img_mem->paddr >> 8));
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFBASE1, (uint32_t)((img_mem->paddr >> 8) >> 32) & 0x1ff);
  for (uint32_t done = 0; done < booter->code_sz; done += 256) {
    if (tinynv_wait_reg(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, FLD(NV_PFALCON_FALCON_DMATRFCMD, FULL), 0,
                        5000, "tensor_unlock: IMEM DMA queue")) goto fail_img;
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFMOFFS, done);
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFFBOFFS, booter->code_off + done);
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, cmd);
  }
  if (tinynv_wait_reg(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, FLD(NV_PFALCON_FALCON_DMATRFCMD, IDLE),
                      FLD(NV_PFALCON_FALCON_DMATRFCMD, IDLE), 10000, "tensor_unlock: IMEM DMA")) goto fail_img;

  // DMEM: mirrors flcn_dma(d, sec2, cmd, dest=0, mem_off=0, src=img_paddr+data_off, size=data_sz)
  cmd = NV_SET(NV_PFALCON_FALCON_DMATRFCMD, WRITE, 0) |
        NV_SET(NV_PFALCON_FALCON_DMATRFCMD, SIZE, NV_PFALCON_FALCON_DMATRFCMD_SIZE_256B) |
        NV_SET(NV_PFALCON_FALCON_DMATRFCMD, CTXDMA, 0) |
        NV_SET(NV_PFALCON_FALCON_DMATRFCMD, IMEM, 0) | NV_SET(NV_PFALCON_FALCON_DMATRFCMD, SEC, 0);
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFBASE, (uint32_t)((img_mem->paddr + booter->data_off) >> 8));
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFBASE1,
              (uint32_t)(((img_mem->paddr + booter->data_off) >> 8) >> 32) & 0x1ff);
  for (uint32_t done = 0; done < booter->data_sz; done += 256) {
    if (tinynv_wait_reg(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, FLD(NV_PFALCON_FALCON_DMATRFCMD, FULL), 0,
                        5000, "tensor_unlock: DMEM DMA queue")) goto fail_img;
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFMOFFS, done);
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFFBOFFS, done);
    tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, cmd);
  }
  if (tinynv_wait_reg(d, sec2 + NV_PFALCON_FALCON_DMATRFCMD, FLD(NV_PFALCON_FALCON_DMATRFCMD, IDLE),
                      FLD(NV_PFALCON_FALCON_DMATRFCMD, IDLE), 10000, "tensor_unlock: DMEM DMA")) goto fail_img;

  // BROM params: PKC offset is where the stock sig sits in DMEM (patch_loc - data_off)
  uint32_t sig_dmem = STOCK_SIG_DMEM;
  tinynv_wr32(d, sec2 + NV_PFALCON2_FALCON_BROM_PARAADDR(0), sig_dmem);
  tinynv_wr32(d, sec2 + NV_PFALCON2_FALCON_BROM_ENGIDMASK, BOOTER_ENGINE_ID);
  tinynv_wr32(d, sec2 + NV_PFALCON2_FALCON_BROM_CURR_UCODE_ID,
              NV_SET(NV_PFALCON2_FALCON_BROM_CURR_UCODE_ID, VAL, BOOTER_UCODE_ID));
  tinynv_wr32(d, sec2 + NV_PFALCON2_FALCON_MOD_SEL,
              NV_SET(NV_PFALCON2_FALCON_MOD_SEL, ALGO, NV_PFALCON2_FALCON_MOD_SEL_ALGO_RSA3K));

  // boot vector, mailbox (WprMeta address), start
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_BOOTVEC, booter->code_off);
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_MAILBOX0, (uint32_t)meta_mem->addrs[0]);
  tinynv_wr32(d, sec2 + NV_PFALCON_FALCON_MAILBOX1, (uint32_t)(meta_mem->addrs[0] >> 32));

  fprintf(stderr, "libtinynv: tensor_unlock: firing staged 570.144 booter on sec2 (sig_dmem %#x, meta %#llx)\n",
          sig_dmem, (unsigned long long)meta_mem->addrs[0]);

  tinynv_flcn_start_cpu(d, sec2);

  // poll FEAT_OVR_PLM for flip (adapted from nv-uefi-unlocker BooterWait::PlmFlip)
  double start = tinynv_now_s(), deadline = start + 5.0;
  enum tinynv_tensor_poll_result poll = TINYNV_TENSOR_POLL_WAIT;
  for (;;) {
    if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost while polling PLM");
    uint32_t cpuctl = tinynv_rd32(d, sec2 + NV_PFALCON_FALCON_CPUCTL);
    uint32_t plm = tinynv_rd32(d, FEAT_OVR_PLM);
    uint32_t witness = tinynv_rd32(d, FEAT_SS0);
    if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost while polling PLM");
    poll = tinynv_tensor_poll_status(plm, witness,
        NV_GET(cpuctl, NV_PFALCON_FALCON_CPUCTL, HALTED), tinynv_now_s() >= deadline);
    if (poll == TINYNV_TENSOR_POLL_OPEN) {
      fprintf(stderr, "libtinynv: tensor_unlock: PLM opened after %.3f s\n", tinynv_now_s() - start);
      break;
    }
    if (poll != TINYNV_TENSOR_POLL_WAIT) break;
    tu_usleep(75);
  }

  if (poll == TINYNV_TENSOR_POLL_FEAT_UNREADABLE)
    return tinynv_fail("tensor_unlock: FEAT block unreadable while polling PLM");
  if (poll == TINYNV_TENSOR_POLL_HALTED) {
    uint32_t plm = tinynv_rd32(d, FEAT_OVR_PLM);
    uint32_t mbox0 = tinynv_rd32(d, sec2 + NV_PFALCON_FALCON_MAILBOX0);
    return tinynv_fail("tensor_unlock: booter halted without opening PLM (PLM %#x, mailbox %#x)", plm, mbox0);
  }
  if (poll == TINYNV_TENSOR_POLL_TIMEOUT)
    return tinynv_fail("tensor_unlock: timed out after 5 seconds waiting for PLM to open");
  return 0;

fail_img:
  return -1;
}

int tinynv_tensor_option_check(void) {
  const char *env = getenv("TINYNV_TENSOR_UNLOCK");
  if (!env || !*env || !strcmp(env, "0") || !strcmp(env, "1")) return 0;
  return tinynv_fail("TINYNV_TENSOR_UNLOCK must be 0 or 1, got '%s'", env);
}

int tinynv_tensor_unlock(tinynv_gpu_t *g) {
  const char *env = getenv("TINYNV_TENSOR_UNLOCK");
  if (!env || !*env) return 0;
  if (tinynv_tensor_option_check()) return -1;

  tinynv_dev_t *d = &g->dev;
  if (d->architecture != 0x17) {
    fprintf(stderr, "libtinynv: tensor_unlock: skipped (arch %#x, only Ampere 0x17 supported)\n", d->architecture);
    return 0;
  }

  int want_lock = strcmp(env, "0") == 0;
  uint32_t plm = tinynv_rd32(d, FEAT_OVR_PLM);
  uint32_t ss0 = tinynv_rd32(d, FEAT_SS0);
  uint32_t ss1 = tinynv_rd32(d, FEAT_SS1);
  if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost reading FEAT registers");
  fprintf(stderr, "libtinynv: tensor_unlock: PLM=%#x SS0=%#x SS1=%#x\n", plm, ss0, ss1);

  // A PLM of all ones also denotes an inaccessible MMIO block. Require a
  // non-error read in the same block before interpreting that value as open.
  if (!tinynv_feat_block_responds(ss0) || !tinynv_feat_block_responds(ss1) || plm == TINYNV_FEAT_BADF ||
      !tinynv_feat_block_responds(tinynv_rd32(d, FEAT_READOUT_1)))
    return tinynv_fail("tensor_unlock: FEAT block is unreadable");
  if (g->tensor.verify_after_reset) {
    g->tensor.verify_after_reset = 0;
    if (ss0 != g->tensor.expected_ss0 || ss1 != g->tensor.expected_ss1)
      return tinynv_fail("tensor_unlock: selectors changed across reset (SS0 %#x SS1 %#x)", ss0, ss1);
  }
  if (want_lock && !(ss0 & 0x88888888u) && !(ss1 & 8u)) {
    fprintf(stderr, "libtinynv: tensor_unlock: selector override enable bits already clear\n");
    return 0;
  }
  if (!want_lock && ss0 == SS0_UNLOCK && ss1 == SS1_UNLOCK) {
    fprintf(stderr, "libtinynv: tensor_unlock: speed-select overrides already present\n");
    return 0;
  }
  uint32_t target0 = want_lock ? ss0 & 0x77777777u : SS0_UNLOCK;
  uint32_t target1 = want_lock ? ss1 & ~8u : SS1_UNLOCK;

  int did_exploit = 0;
  if (plm == 0xFFFFFFFFu) {
    fprintf(stderr, "libtinynv: tensor_unlock: PLM already open, skipping exploit fire\n");
    goto write_selectors;
  }
  if (want_lock)
    fprintf(stderr, "libtinynv: tensor_unlock: PLM gate closed; must open it to clear selector overrides\n");

  {
    if (boot_image_ready(&g->flcn.booter)) return -1;
    if (select_stock_signature(g)) return -1;

    // build V67 payload and allocate DMA memory
    uint8_t *v67 = malloc(V67_SIZE);
    if (!v67) return tinynv_fail("tensor_unlock: no memory for V67");
    build_v67(v67);

    tinynv_bootmem_t *v67_mem = &g->tensor.payload, *meta_mem = &g->tensor.meta;
    if (tinynv_alloc_boot_mem(&g->mm, V67_SIZE, v67, -1, v67_mem)) {
      tinynv_tensor_cleanup(g);
      free(v67);
      return -1;
    }
    free(v67);
    if (nv_dead(d->pci)) { tinynv_tensor_cleanup(g); return -1; }

    // Build a modified WprMeta: copy the existing metadata, replace its signature with V67.
    tinynv_wpr_meta_t meta;
    if (g->gsp.wpr_meta.size < sizeof(meta)) {
      tinynv_tensor_cleanup(g);
      return tinynv_fail("tensor_unlock: existing WprMeta too small");
    }
    nv_rd_block(&g->gsp.wpr_meta.view, 0, &meta, sizeof(meta));
    if (nv_dead(d->pci)) { tinynv_tensor_cleanup(g); return -1; }
    meta.sysmemAddrOfSignature = v67_mem->addrs[0];
    meta.sizeOfSignature = V67_SIZE;

    if (tinynv_alloc_boot_mem(&g->mm, sizeof(meta), &meta, -1, meta_mem)) {
      tinynv_tensor_cleanup(g);
      return -1;
    }
    if (nv_dead(d->pci)) { tinynv_tensor_cleanup(g); return -1; }

    int rc = fire_v67(g, meta_mem);

    if (!g->tensor.pending) tinynv_tensor_cleanup(g);

    if (rc) return -1;
    did_exploit = 1;
  }

write_selectors:
  tinynv_wr32(d, FEAT_SS0, target0);
  tinynv_wr32(d, FEAT_SS1, target1);
  uint32_t ss0_rb = tinynv_rd32(d, FEAT_SS0), ss1_rb = tinynv_rd32(d, FEAT_SS1);
  uint32_t readout = tinynv_rd32(d, FEAT_READOUT_1);
  if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost writing selectors");
  fprintf(stderr, "libtinynv: tensor_unlock: SS0=%#x SS1=%#x readout=%#x\n", ss0_rb, ss1_rb, readout);
  int selectors_ok = tinynv_tensor_selectors_match(target0, target1, ss0_rb, ss1_rb, readout);
  // Restore the observed gate where possible. GA106 has been observed to retain
  // bit 6 (8f -> ef); accept that known closed readback but never all-ones.
  if (did_exploit || plm != 0xffffffffu) tinynv_wr32(d, FEAT_OVR_PLM, plm);
  uint32_t plm_rb = tinynv_rd32(d, FEAT_OVR_PLM);
  ss0_rb = tinynv_rd32(d, FEAT_SS0); ss1_rb = tinynv_rd32(d, FEAT_SS1);
  if (nv_dead(d->pci)) return tinynv_fail("tensor_unlock: transport lost verifying selectors");
  int plm_ok = tinynv_tensor_plm_restore_matches(plm, plm_rb);
  if (!selectors_ok || ss0_rb != target0 || ss1_rb != target1 || !plm_ok) {
    int rollback_ok = 0;
    if (tinynv_feat_block_responds(ss0_rb) && tinynv_feat_block_responds(ss1_rb) &&
        tinynv_feat_block_responds(tinynv_rd32(d, FEAT_READOUT_1))) {
      tinynv_wr32(d, FEAT_SS0, ss0);
      tinynv_wr32(d, FEAT_SS1, ss1);
      rollback_ok = tinynv_rd32(d, FEAT_SS0) == ss0 && tinynv_rd32(d, FEAT_SS1) == ss1;
    }
    return tinynv_fail("tensor_unlock: selector/PLM verification failed (SS0 %#x SS1 %#x PLM %#x; "
                       "expected %#x/%#x/%#x, rollback %s)",
                       ss0_rb, ss1_rb, plm_rb, target0, target1, plm, rollback_ok ? "verified" : "unverified");
  }
  if (!did_exploit) return 0;
  g->tensor.expected_ss0 = target0; g->tensor.expected_ss1 = target1;
  g->tensor.verify_after_reset = 1;
  g->tensor.retry = 1;
  return tinynv_fail("tensor_unlock: selector change requires cold reset and fresh firmware boot");
}

void tinynv_tensor_cleanup(tinynv_gpu_t *g) {
  if (g->tensor.payload.size) tinynv_free_boot_mem(&g->mm, &g->tensor.payload);
  if (g->tensor.meta.size) tinynv_free_boot_mem(&g->mm, &g->tensor.meta);
  g->tensor.pending = 0;
  g->tensor.retry = 0;
  // verify_after_reset and expected_ss0/ss1 kept for the retry path; gpu_open's memset zeros them on a fresh open
}
