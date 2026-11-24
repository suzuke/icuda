// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/gpu.c.
// Audit: docs/audit/D-execution.md (gpu.c: fix H4; L13).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// Bringing a GPU up, in the order the oracle does it.
//
// The order is not cosmetic. Both firmware blocks allocate before either touches hardware, because the chain of trust
// message the falcon sends carries the addresses of GSP-RM's structures inside it. Doing the falcon's hardware step
// before GSP-RM has placed its metadata would send the FSP a message pointing at nothing.
#include "gpu.h"
#include "tinynv_internal.h"
#include "nv_regs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef ICUDA_TENSOR_UNLOCK
#include "tensor_unlock.h"
#include "tensor_unlock_state.h"
#else
#include "tensor_cut.h"
#endif

int tinynv_gpu_open(tinynv_gpu_t *g, icd_dev_t *pci) {
#ifdef ICUDA_TENSOR_UNLOCK
  if (tinynv_tensor_option_check()) return -1;
#else
  if (tinynv_tensor_unlock_cut()) return -1;
#endif
  memset(g, 0, sizeof(*g));
  icd_lost_init(&g->lost, pci, &g->dev.mmio);   // port: the latch is libicuda's; BAR0 is the window it asks
  if (tinynv_dev_early_init(&g->dev, pci)) return -1;
  if (tinynv_dev_mmu_init(&g->dev)) return -1;
  // audit C-H2: the two steps above end a failed open themselves (dev.c, tinynv_dev_open_failed); this one is after
  // bus mastering went on as well, so it ends the open the same way: the session is latched lost, naming bus mastering,
  // and its owner clears it on the disconnect. The driver never clears bus mastering itself.
  if (tinynv_mm_init(&g->mm, &g->dev)) { tinynv_dev_open_failed(&g->dev); return -1; }
  g->flcn.gpu = g;
  g->gsp.gpu = g;
  return 0;
}

int tinynv_gpu_init_sw(tinynv_gpu_t *g) {
  if (tinynv_flcn_init_sw(g)) return -1;
  return tinynv_gsp_init_sw(g);
}

int tinynv_gpu_init_hw(tinynv_gpu_t *g) {
  if (tinynv_flcn_init_hw(g)) return -1;
  return tinynv_gsp_init_hw(g);
}

// A boot that did not finish, undone far enough to be made again. GSP-RM is not asked to leave - it is the thing that
// never answered - so this is the falcon half of the unload alone: the images staged into the boot's own slots, the
// GSP falcon reset out from under whatever is on it, FWSEC-SB, booter_unload, the region register read back as zero.
// Then every host-side structure the firmware was handed is freed and rebuilt, because a firmware that half-started
// may have written into its queues and argument blocks, and a second boot has to begin from what the first began from.
static int unmake_boot(tinynv_gpu_t *g) {
  // Not the unload's falcon half: on a card that has just lost and regained its configuration SEC2 would not run
  // booter_unload (it sat "stopped", 2026-09-21), and a firmware that never answered cannot be asked to leave. The
  // reset through the backend is what the quiesce does after every failed boot, and every boot after one of those came
  // up cold today, so it is what a retry is made of.
  // Keep bus mastering off from the reset through every DMA unmap. SEC2 may
  // still hold the tensor payload and booter image when the boot failed.
  if (tinynv_dev_reset_cold_no_master(&g->dev)) return -1;
#ifdef ICUDA_TENSOR_UNLOCK
  tinynv_tensor_cleanup(g);
#endif
  tinynv_gsp_fini(g);
  tinynv_flcn_fini(g);
  memset(&g->gsp, 0, sizeof(g->gsp));
  memset(&g->flcn, 0, sizeof(g->flcn));
  g->flcn.gpu = g;
  g->gsp.gpu = g;
  return tinynv_dev_resume_master(&g->dev);
}

int tinynv_gpu_boot_firmware(tinynv_gpu_t *g) {
  // Three, because on the 3060 that loses its configuration under a booting firmware (2026-09-21) the loss is a
  // per-boot event: the boot after a lost one usually comes up. A retry is cheap - five seconds - against the
  // alternative, which is a process that reports a failed boot and a person who power-cycles the enclosure.
  // Six, not three: the window loss is roughly even odds per boot on this enclosure's supply, so three attempts
  // fail together about one run in eight (the 35B-A3B bench on 2026-09-21 lost all three, on a card at 38.8 C - not
  // thermal). Six brings all-failing to about one in fifty, at ~12 s per lost attempt. TINYNV_BOOT_ATTEMPTS
  // overrides. A workaround for a marginal supply, not a fix: a supply that held would not clear the configuration.
  int attempts = nv_live(g->dev.pci) && !g->dev.fmc_boot ? 6 : 1;
  { const char *e = getenv("TINYNV_BOOT_ATTEMPTS"); if (e && *e && atoi(e) > 0) attempts = atoi(e); }
  for (int attempt = 1;; attempt++) {
    if (tinynv_gpu_init_sw(g)) return -1;
    if (!tinynv_gpu_init_hw(g)) {
      if (attempt > 1) fprintf(stderr, "tinynv: the firmware came up on boot attempt %d\n", attempt);
      return 0;
    }
#ifdef ICUDA_TENSOR_UNLOCK
    // SEC2 may still DMA into the booter buffers, even when the transaction failed.
    if (g->tensor.pending) {
      char why[512];
      snprintf(why, sizeof why, "%s", tinynv_last_error());
      int retry = tinynv_tensor_retry_after_reset(1, g->tensor.retry, attempt, attempts);
      fprintf(stderr, "tinynv: tensor transaction requires a cold reset (%s)\n", why);
      if (unmake_boot(g))
        return g->tensor.pending
          ? tinynv_fail("%s; device reset failed; retaining DMA buffers until device quiesce", why)
          : tinynv_fail("%s; bus mastering did not resume after cold-reset cleanup", why);
      if (!retry) return tinynv_fail("%s", why);
      continue;
    }
#endif
    if (attempt >= attempts || !g->gsp.init_timed_out) return -1;
    char why[512];
    snprintf(why, sizeof why, "%s", tinynv_last_error());
    fprintf(stderr, "tinynv: boot attempt %d did not finish (%s)%s; tearing the firmware down and booting again\n",
            attempt, why, g->dev.windows_restored ? " - the card's configuration had been cleared under it" : "");
    if (unmake_boot(g)) {
      fprintf(stderr, "tinynv: could not undo the failed boot (%s), so there will be no second attempt\n", tinynv_last_error());
      return tinynv_fail("%s", why);
    }
  }
}

// Why the card is unloaded rather than left "idle warm" with the firmware resident, which is what this did until
// 2026-09-17: a resident firmware makes the next open reset the card first, and on a 3060 over thunderbolt that reset
// path produced a GSP-RM that came up, ran its register sequence and never sent its start-up notice - every second
// boot of the afternoon, and the only cure was a replug. The recorded boot, the one this driver reproduces operation
// for operation, is of a cold card. So leave the card cold: the way NVIDIA's driver and nouveau leave it, with the
// firmware told, halted and its region torn down. TINYNV_UNLOAD=0 restores the old behaviour, for comparison.
int tinynv_gpu_unload(tinynv_gpu_t *g) {
  if (!g->gsp.up) return 0;         // nothing came up, so there is nothing to tell
  if (tinynv_gpu_lost(g)) {                    // nothing can reach it: the notice would only wait out its timeouts (lost.c)
    fprintf(stderr, "libtinynv: the gpu is lost, so gsp-rm is not told to unload\n");
    return -1;
  }
  if (!nv_live(g->dev.pci)) return 0;  // a recording ends where it ends
  const char *knob = getenv("TINYNV_UNLOAD");
  // The chain-of-trust path has no booter_unload, and its reset-on-open works on the 5090 in the AORUS box, so it stays
  // resident by default. It does NOT work on GB203 (RTX PRO 4000 SFF) in a Razer Core X (2026-09-30): after the reset
  // GSP_INIT_DONE comes back NV_ERR_TIMEOUT with WPR2 cleared - the 3060's failure above. TINYNV_UNLOAD=1, said
  // explicitly, unloads it as NVIDIA's kgspUnloadRm + kgspTeardown_GH100 do: the notice, the suspended mailbox, then
  // the RISC-V halt that lets ACR and the FMC finish their shutdown and take WPR2 down, so the next open is cold.
  if (g->dev.fmc_boot) {
    if (!knob || strcmp(knob, "1")) return 0;
    if (tinynv_gsp_unload(g)) {
      fprintf(stderr, "libtinynv: the unload did not complete: %s. The next open will reset the card\n", tinynv_last_error());
      return -1;
    }
    double t0 = tinynv_now_s();
    uint32_t cpuctl;
    // port: a latched session ends the wait (its all ones would read as HALTED), and is reported as such below
    while (!NV_GET(cpuctl = tinynv_rd32(&g->dev, g->flcn.falcon + NV_PRISCV_RISCV_CPUCTL), NV_PRISCV_RISCV_CPUCTL, HALTED) &&
           !nv_dead(g->dev.pci) && tinynv_now_s() - t0 < 5.0) {}
    if (nv_dead(g->dev.pci)) return tinynv_fail_xport(g->dev.pci, ICD_ELOST, "waiting for the risc-v halt after the unload");
    uint32_t wpr2 = tinynv_rd32(&g->dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    fprintf(stderr, "libtinynv: chain-of-trust unload: riscv %s after %.2f s (cpuctl %#x), WPR2 %s\n",
            NV_GET(cpuctl, NV_PRISCV_RISCV_CPUCTL, HALTED) ? "halted" : "NOT halted", tinynv_now_s() - t0, cpuctl,
            wpr2 ? "STILL UP - the next open will reset the card" : "down - the next open is cold");
    return 0;
  }
  if (knob && !strcmp(knob, "0")) {
    fprintf(stderr, "libtinynv: TINYNV_UNLOAD=0: gsp-rm is left resident, and the next open will reset the card first\n");
    return 0;
  }
  if (tinynv_flcn_unload_prepare(g) || tinynv_gsp_unload(g) || tinynv_flcn_unload_hw(g)) {
    fprintf(stderr, "libtinynv: the unload did not complete: %s. The card is left as it is; the next open will reset it, "
                    "and if that fails too a replug re-enumerates it\n", tinynv_last_error());
    return -1;
  }
  return 0;
}

int tinynv_gpu_close(tinynv_gpu_t *g) {
  // THE ORDER IS THE POINT AND IT USED TO BE WRONG. It was gsp_fini, flcn_fini, quiesce - which took the mappings
  // away FIRST and dropped bus mastering afterwards. gsp_fini frees gsp->queues, which is host memory the firmware
  // DMAs into, so every exit opened a window where a card still mastering the bus pointed at translations that had
  // just been destroyed - the shape macOS latches as a fault that only a re-enumeration clears.
  //
  // Three things now happen in the only order that works:
  //
  //   1. TELL THE FIRMWARE TO LEAVE (the Ampere unload). An RPC, so it has to go out while the card can still read
  //      the queue - ahead of the quiesce, never after it. This is the half the quiesce-first commit promised would
  //      follow; on the chain-of-trust boot path (the 5090) it is a no-op by its own first checks.
  //   2. DROP BUS MASTERING, before anything is unmapped.
  //   3. TAKE THE MEMORY AWAY. gsp_fini frees the queues, by which point the card cannot reach them at all.
  //
  // Step 2 is the half that does not depend on the firmware cooperating: whatever the firmware believes it is still
  // doing, a card that is not a bus master cannot reach host memory.
  // port-status gpu.c:149 (D-H4): the unload's status is kept and returned, not dropped. A firmware that was not told
  // to leave does not change what happens next - the quiesce below is what makes the frees safe - but the caller is
  // told, and the next open resets the card.
  int unloaded = tinynv_gpu_unload(g);
  char unload_why[256] = "";
  if (unloaded) snprintf(unload_why, sizeof unload_why, "%s", tinynv_last_error());
  // port: icd_quiesce's answer gates the frees (transport.md: "gpu.c:162 is the site that matters"). ICD_BM_UNKNOWN
  // (a lost session, a refused write, MASTER still set) means the card may still reach the queues, so they are left to
  // the session's end, which the owner (icudad) turns into a bus-master clear.
  int bm = tinynv_dev_quiesce(&g->dev);
  if (bm != ICD_BM_OFF) {
    fprintf(stderr, "libtinynv: bus mastering not confirmed off: the gsp queues and falcon images are left to the "
                    "session's end, not freed\n");
    return bm;
  }
#ifdef ICUDA_TENSOR_UNLOCK
  tinynv_tensor_cleanup(g);
#endif
  tinynv_gsp_fini(g);
  tinynv_flcn_fini(g);
  if (unloaded)
    return tinynv_fail("the firmware was not unloaded (%s); bus mastering is off and its memory was given back, and the "
                       "next open resets the card", unload_why);
  return bm;
}
