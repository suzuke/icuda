// Ported from macuda 4dfe821 cuda-shim/libtinynv/test/test_dev.c (phase 1b skeleton; libicuda/docs/port-status.md).


#include "gpu.h"
#include "icuda_replay.h"
#include "sha256.h"
#include "tinynv_internal.h"
#include "nv_regs.h"
#include "../self-replay-check.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define GAP_OPS 0


#define TOLERATED_READS 1069

static int fails;
static int g_self;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)


static void checker_selftest(const char *prefix) {
  icd_dev_t *neg;
  if (icd_open_replay(prefix, &neg) != ICD_OK) return;
  icd_bar_t m;
  icd_bar_open(neg, 0, 0, 0, &m);
  nv_rd32(&m, 0x1fa828);
  { uint32_t v; (void)icd_cfg_rd(neg, 0x04, 2, &v); }
  nv_rd32(&m, 0x0);
  icd_replay_stats_t ns;
  icd_replay_stats(neg, &ns);
  printf("checker self-test: omitting one recorded write gives %zu divergences, %zu missed writes -> %s\n",
         ns.divergences, ns.skipped_writes, ns.divergences && ns.skipped_writes ? "refused, good" : "ACCEPTED, the checker is blind");
  CHECK(ns.divergences && ns.skipped_writes, "the checker tolerated an omitted write");
  icd_close(neg);


  if (icd_open_replay(prefix, &neg) != ICD_OK) return;
  tinynv_dev_t d2;
  if (!tinynv_dev_early_init(&d2, neg) && !tinynv_dev_mmu_init(&d2)) {
    icd_dma_t d;
    int arc = icd_dma_alloc(neg, 0x50, &d);
    icd_replay_stats(neg, &ns);


    if (g_self && arc != ICD_OK && !ns.divergences) {
      printf("checker self-test: this recording has no allocation after the open (%s): the order-matched case does not apply\n",
             icd_last_error());
      icd_close(neg);
      goto books;
    }
    printf("checker self-test: allocating over an omitted write gives %zu divergences, %zu missed writes -> %s\n",
           ns.divergences, ns.skipped_writes, ns.divergences && ns.skipped_writes ? "refused, good" : "ACCEPTED, the checker is blind");
    CHECK(ns.divergences && ns.skipped_writes, "an allocation stepped over a recorded write for free");
  }
  icd_close(neg);

books:


  if (icd_open_replay(prefix, &neg) != ICD_OK) return;
  icd_bar_t m2;
  icd_bar_open(neg, 0, 0, 0, &m2);
  nv_rd32(&m2, 0x1fa828);
  icd_replay_break_books_for_test(neg);
  nv_rd32(&m2, 0x0);
  icd_replay_stats(neg, &ns);
  printf("checker self-test: unaccounted progress gives %zu divergences -> %s\n", ns.divergences,
         ns.divergences ? "refused, good" : "ACCEPTED, the books do not have to balance");
  CHECK(ns.divergences, "the cursor moved without accounting and nothing noticed");
  icd_close(neg);
}


#define TRACE_SHA "f031b84cb4fa180cbec1315a9203cd5f46efacd5fc1ae22281d9defda7543caf"


// port: macuda's tinynv_replay_fingerprint (pci_replay.c:571-588) was not ported with the replay backend (it needs
// sha256.c, module C; include/icuda_replay.h), so the test carries it
static int replay_fingerprint(const char *prefix, char out[65]) {
  tinynv_sha256_t c;
  tinynv_sha256_init(&c);
  for (int i = 0; i < 2; i++) {
    char path[1024];
    snprintf(path, sizeof(path), "%s.%s", prefix, i ? "blob" : "trace");
    FILE *f = fopen(path, "rb");
    if (!f) return tinynv_fail("replay: %s: cannot open to fingerprint it", path);
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) tinynv_sha256_update(&c, buf, n);
    fclose(f);
  }
  uint8_t digest[32];
  tinynv_sha256_final(&c, digest);
  tinynv_sha256_hex(digest, out);
  return 0;
}


static const char *const SEQ_KNOBS[] = {"TINYNV_START_RESET", "TINYNV_UNLOAD", "TINYNV_FAITHFUL", "TINYNV_PCIE_LINK_SPEED",
                                        "TINYNV_BOOT_ATTEMPTS", "TINYNV_TEST_MMU_VER", "TINYNV_INIT_TIMEOUT", "TINYNV_SENSORS"};
static void self_recording(const char *prefix) {
  char path[1024], line[512];
  snprintf(path, sizeof(path), "%s.trace", prefix);
  FILE *f = fopen(path, "r");
  if (!f) return;
  int n = 0;
  while (fgets(line, sizeof(line), f) && n++ < 400 && line[0] == '#') {
    if (!strncmp(line, "# icuda-record v1", 17)) {
      g_self = 1;
      for (size_t i = 0; i < sizeof(SEQ_KNOBS) / sizeof(*SEQ_KNOBS); i++) unsetenv(SEQ_KNOBS[i]);
      printf("a libicuda recording (%.*s): its own driver is the reference, replayed under its recorded knobs\n",
             (int)strcspn(line + 2, "\n"), line + 2);
    }
    char *eq;
    if (g_self && !strncmp(line, "# env TINYNV_", 13) && (eq = strchr(line + 6, '='))) {
      line[strcspn(line, "\n")] = 0;
      *eq = 0;
      setenv(line + 6, eq + 1, 1);
      printf("  recorded knob: %s=%s\n", line + 6, eq + 1);
    }
  }
  fclose(f);
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <trace prefix>\n", argv[0]); return 2; }

  self_recording(argv[1]);
  char fingerprint[65] = "";
  if (replay_fingerprint(argv[1], fingerprint)) { fprintf(stderr, "%s\n", tinynv_last_error()); return 1; }
  printf("recording: %s\n", fingerprint);


  const char *self_pin = getenv("ICUDA_TRACE_SHA");
  if (g_self) {
    if (self_pin && *self_pin) CHECK(!strcmp(fingerprint, self_pin), "the recording is not the one ICUDA_TRACE_SHA names (%s)", self_pin);
  } else if (strcmp(fingerprint, TRACE_SHA)) {
    printf("  this is not the recording these expectations were written against (%s).\n", TRACE_SHA);
    printf("  re-point the test at the old one, or set TINYNV_ALLOW_NEW_TRACE=1 and re-check every number below by hand.\n");
    CHECK(getenv("TINYNV_ALLOW_NEW_TRACE"), "the recording changed and the expectations were not re-checked");
  }

  icd_dev_t *pci;
  if (icd_open_replay(argv[1], &pci) != ICD_OK) { fprintf(stderr, "replay: %s\n", icd_last_error()); return 1; }


// The recording is of the oracle's boot (tinygrad's NV driver through the wire proxy)
  static const char *why_notifier = "channel-alloc params: the error notifier is described as FB memory with its real "
                                    "size, and the PBDMA acquire timeout is asked for; the recording carries the oracle's bug";
  int declared[3] = {450516, 454026, 0}, declared_here[3] = {0, 0, 0}, ndeclared = 2;


  { const char *mu = getenv("TINYNV_EXPECT_MUTANT"); if (mu && atoi(mu) > 0) declared[ndeclared++] = atoi(mu); }
  if (g_self) ndeclared = 0;
  for (int i = 0; i < ndeclared; i++) {
    int e = icd_replay_expect_write(pci, declared[i], why_notifier);
    declared_here[i] = e == 0;
    if (e < 0) { printf("  FAIL: no room to declare the expected write difference at line %d\n", declared[i]); }
    else if (e > 0) printf("  declared write difference at line %d is not a write in this trace (another recording); not held against this run\n", declared[i]);
  }

  tinynv_gpu_t g;
  int rc = tinynv_gpu_open(&g, pci);
  if (rc) printf("bring-up failed: %s\n", tinynv_last_error());
  else {
    printf("chip %s (arch %#x impl %u, boot0 %#x), %s boot, mmu v%d%s\n", g.dev.chip_name, g.dev.architecture,
           g.dev.implementation, g.dev.chip_id, g.dev.fmc_boot ? "chain of trust" : "vbios", g.dev.mmu_ver,
           g.dev.wpr2_was_up ? ", chip was reset on arrival" : "");
    printf("vram %llu MB, bar1 window %llu MB (%s bar)\n", (unsigned long long)(g.dev.vram_size >> 20),
           (unsigned long long)(g.dev.vram.size >> 20), g.dev.large_bar ? "large" : "small");
    printf("memory: boot %llu MB, page tables %llu MB at %#llx, the rest %llu MB at %#llx; root table at %#llx\n",
           (unsigned long long)(g.mm.boot.size >> 20), (unsigned long long)(g.mm.ptable.size >> 20),
           (unsigned long long)g.mm.ptable.base, (unsigned long long)(g.mm.pa.size >> 20),
           (unsigned long long)g.mm.pa.base, (unsigned long long)g.mm.root_page_table);


    CHECK(g_self || g.mm.pa.base == 0x4200000ull, "the video-memory region starts at %#llx, not 0x4200000, so the reservation "
          "moved the page tables and the replay below cannot match", (unsigned long long)g.mm.pa.base);
    CHECK(g.mm.pa.base + g.mm.pa.size == g.dev.vram_size - TINYNV_FW_RESERVE_TOP,
          "the manager stops at %#llx, not %llu MB under the top of %llu MB",
          (unsigned long long)(g.mm.pa.base + g.mm.pa.size), (unsigned long long)(TINYNV_FW_RESERVE_TOP >> 20),
          (unsigned long long)(g.dev.vram_size >> 20));
  }


  const char *first_image = g.dev.fmc_boot ? "fmc-" TINYNV_FW_VER ".bin" : "booter_load-" TINYNV_FW_VER ".bin";
  char probe_path[1024];
  snprintf(probe_path, sizeof probe_path, "%s/nvidia/%s/gsp/%s", tinynv_fw_root(), g.dev.fw_name, first_image);
  FILE *probe = !rc && *tinynv_fw_root() ? fopen(probe_path, "rb") : NULL;
  int have_fw = probe != NULL;
  if (probe) fclose(probe);
  int allow_no_fw = getenv("TINYNV_ALLOW_NO_FIRMWARE") != NULL;
  if (have_fw) {}
  else if (!rc) {
    printf("no firmware under %s: %s\n", *tinynv_fw_root() ? tinynv_fw_root() : "(nowhere configured)", tinynv_last_error());
    printf("  this run stops after bring-up and covers 12 of the operations the firmware boot needs.\n");
    printf("  run toolchain/fetch-firmware.sh, or set TINYNV_ALLOW_NO_FIRMWARE=1 to accept the reduced run deliberately.\n");
    CHECK(allow_no_fw, "firmware is missing and the reduced run was not asked for");
  }


  int sw = have_fw ? tinynv_gpu_init_sw(&g) : -1;
  if (sw && have_fw) printf("software init: %s\n", tinynv_last_error());
  else if (!sw) {
    printf("firmware: fmc %zu KB, gsp-rm %zu MB under a %zu page radix tree, riscv bootloader %zu KB (code %#x data %#x manifest %#x)\n",
           g.flcn.fmc_image.size >> 10, g.gsp.gsp_image_size >> 20, g.gsp.radix3.naddrs, g.gsp.bootloader_size >> 10,
           g.gsp.bl_desc.monitorCodeOffset, g.gsp.bl_desc.monitorDataOffset, g.gsp.bl_desc.manifestOffset);
    printf("placed: boot args at %#llx, fmc at %#llx, libos args at %#llx, wpr metadata at %#llx\n",
           (unsigned long long)g.flcn.boot_args_sysmem, (unsigned long long)g.flcn.fmc_sysmem,
           (unsigned long long)g.gsp.libos_args_sysmem, (unsigned long long)g.gsp.wpr_meta_sysmem);
  }


  int cot = sw ? 1 : tinynv_flcn_init_hw(&g);
  if (!cot) printf("chain of trust accepted: the gsp falcon has left boot lockdown\n");
  else if (!sw) printf("chain of trust: %s\n", tinynv_last_error());

  int hw = cot ? 1 : tinynv_gsp_init_hw(&g);
  if (!hw) printf("gsp-rm is up: it answered on the status queue and the memory windows are retargeted\n");
  if (!hw) {
    printf("register sequences gsp-rm asked the driver to run: %u\n", g.gsp.cpu_seq_requests);


    if (g.dev.fmc_boot)
      CHECK(g.gsp.cpu_seq_requests == 0, "the recording requested %u register sequences, which it did not before",
            g.gsp.cpu_seq_requests);
    else
      CHECK(g.gsp.cpu_seq_requests >= 1, "gsp-rm asked for no register sequences on the vbios path, where it always does");
  }
  else if (!cot) printf("gsp-rm: %s\n", tinynv_last_error());

  int obj = hw ? 1 : tinynv_gsp_init_objects(&g);
  if (!obj)
    printf("object tree: client %#x, device %#x, subdevice %#x, address space %#x; %u engines reported\n",
           g.gsp.priv_root, g.gsp.device, g.gsp.subdevice, g.gsp.vaspace, g.gsp.nengines);
  else if (!hw) printf("object tree: %s\n", tinynv_last_error());

  int chan = obj ? 1 : tinynv_gsp_init_channel(&g);
  if (!chan) printf("channel %#x on runlist %u: ring at virtual %#llx (physical %#llx), state at %#llx\n", g.gsp.channel,
                    g.gsp.channel_runlist, (unsigned long long)g.gsp.gpfifo.va,
                    (unsigned long long)g.gsp.gpfifo.ranges[0].paddr, (unsigned long long)g.gsp.ramfc.ranges[0].paddr);
  else if (!obj) printf("channel: %s\n", tinynv_last_error());

  int grc = chan ? 1 : tinynv_gsp_init_gr_context(&g);
  if (!grc) printf("graphics context: %d buffers promoted, compute object %#x, copy object %#x\n", g.gsp.ngrctx,
                   g.gsp.compute_obj, g.gsp.dma_copy_obj);
  else if (!chan) printf("graphics context: %s\n", tinynv_last_error());

  int cli = grc ? 1 : tinynv_gsp_open_client(&g);
  if (!cli) printf("client %#x: device %#x, subdevice %#x, virtual memory %#x, address space %#x, group %#x, share %#x\n",
                   g.gsp.user_root, g.gsp.user_device, g.gsp.user_subdevice, g.gsp.user_virtmem, g.gsp.user_vaspace,
                   g.gsp.user_group, g.gsp.user_ctxshare),
         printf("die: up to %u partitions of %u groups of %u cores (%u at most, not the number enabled), %u warps each,"
                " instruction set %#x; %u groups enabled (%u cores)\n", g.gsp.max_gpcs, g.gsp.max_tpc_per_gpc,
                g.gsp.max_sm_per_tpc, g.gsp.max_gpcs * g.gsp.max_tpc_per_gpc * g.gsp.max_sm_per_tpc, g.gsp.max_warps_per_sm,
                g.gsp.sm_version, g.gsp.num_tpcs, g.gsp.num_tpcs * g.gsp.max_sm_per_tpc);
  if (!cli) CHECK(g.gsp.num_tpcs && g.gsp.max_sm_per_tpc && g.gsp.num_tpcs <= g.gsp.max_gpcs * g.gsp.max_tpc_per_gpc,
                  "the enabled count %u is not within the die's %u", g.gsp.num_tpcs, g.gsp.max_gpcs * g.gsp.max_tpc_per_gpc);
  else if (!grc) printf("client: %s\n", tinynv_last_error());

  int q = cli ? 1 : tinynv_gsp_init_queues(&g);
  if (!q) printf("queues: compute channel %#x token %#x, copy channel %#x token %#x, rings at %#llx\n",
                 g.gsp.compute_q.channel, g.gsp.compute_q.token, g.gsp.copy_q.channel, g.gsp.copy_q.token,
                 (unsigned long long)g.gsp.fifo_mem.va);
  else if (!cli) printf("queues: %s\n", tinynv_last_error());


  if (g_self && have_fw && !q) {
    icd_replay_stats_t before = {0}, after = {0};
    CHECK(!icd_replay_stats(pci, &before), "cannot read replay progress before the firmware carveout check");
    uint32_t lo = tinynv_rd32(&g.dev, NV_PFB_PRI_MMU_WPR2_ADDR_LO);
    uint32_t hi = tinynv_rd32(&g.dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    uint64_t wlo = (uint64_t)(lo >> 4) << 12, whi = hi ? (((uint64_t)(hi >> 4) << 12) + 0x1000) : 0;
    char msg[256];
    int carve = tinynv_mm_check_fw_carveout(&g.mm, wlo, whi, msg, sizeof msg);
    CHECK(!nv_dead(pci) && !carve, "the recorded firmware carveout check failed: %s", tinynv_last_error());
    CHECK(!icd_replay_stats(pci, &after) && after.cursor == before.cursor + 2 && after.ops_done == before.ops_done + 2 &&
          after.skipped == before.skipped && after.divergences == before.divergences,
          "the firmware carveout check did not match exactly two recorded reads");
    printf("firmware carveout: replayed both recorded registers before exec_init\n");
  }

  checker_selftest(argv[1]);

  icd_replay_stats_t s;
  icd_replay_stats(pci, &s);


  printf("replay (%s): %zu of %zu recorded operations reproduced, %zu tolerated, %zu divergences\n",
         tinynv_is_faithful() ? "faithful" : "fast", s.ops_done, s.total, s.skipped, s.divergences);
  printf("  %zu reads and writes issued in total, the difference being polls the recording coalesced\n", s.consumed);


  printf("  %zu timed PCI_COMMAND checks answered from the value held (wall-clock cadence, not tolerated: nothing recorded consumed)\n",
         s.timed_held);
  if (s.skipped) {
    printf("  %zu reads forgiven, each a place and value the driver already held, never a place left unread\n", s.skipped);
    printf("  of those, %zu were the only read-back of a write (a check lost on hardware, not just a repeat)\n",
           s.forgiven_readbacks);

    for (size_t i = 0; i < s.nforgiven && i < 64; i++) {
      size_t first = i, n = 0;
      for (size_t j = 0; j < i; j++)
        if (s.forgiven_res[j] == s.forgiven_res[i] && s.forgiven_off[j] == s.forgiven_off[i] &&
            s.forgiven_is_bar_query[j] == s.forgiven_is_bar_query[i]) { first = j; break; }
      if (first != i) continue;
      if (s.forgiven_is_bar_query[i]) printf("    where bar %d is, asked again, lines", s.forgiven_res[i]);
      else printf("    bar:%d at %#llx, lines", s.forgiven_res[i], (unsigned long long)s.forgiven_off[i]);
      for (size_t j = i; j < s.nforgiven && j < 64; j++)
        if (s.forgiven_res[j] == s.forgiven_res[i] && s.forgiven_off[j] == s.forgiven_off[i] &&
            s.forgiven_is_bar_query[j] == s.forgiven_is_bar_query[i]) { printf(" %d", s.forgiven[j]); n++; }
      printf(" (%zu)\n", n);
    }
  }
  if (s.divergences) printf("  first divergence: %s\n", s.first);
  if (s.skipped_writes) printf("  %zu recorded writes were never issued\n", s.skipped_writes);
  printf("declared gaps: %zu covering %zu operations (unported stages, reported not hidden)\n", s.ngaps, s.gap_ops);


  printf("declared write differences: %zu declared, %zu operations differed as declared (reported, not folded into the divergences)\n",
         s.nexpect, s.expected_diffs);
  for (size_t i = 0; i < s.nexpect; i++) {
    printf("    line %d: %s - %s\n", s.expect_line[i], s.expect_hit[i] ? "FIRED" : "DID NOT FIRE", s.expect_why[i]);
    CHECK(s.expect_hit[i], "the declared difference at line %d did not occur: the driver matches the recording there again, "
                           "or the trace is not the one the declaration was made for - either way the declaration is stale",
          s.expect_line[i]);
  }
  (void)declared_here;
  printf("work submission: %s\n", s.submission_recorded
         ? "recorded, so this trace is evidence about launching as well as booting"
         : "NOT verified in this recording - raw host-memory writes bypass the recorder, so nothing here can verify a launch");
  printf("accounting: cursor %zu = %zu finished + %zu stepped over + %zu gapped\n", s.cursor, s.ops_done, s.skipped, s.gap_ops);
  CHECK(s.cursor == s.ops_done + s.skipped + s.gap_ops, "the replay's books do not balance");


  {
    const char *golden = "test/tolerated-reads.txt";
    if (tinynv_is_faithful()) { }
    else if (g_self) { }
    else if (getenv("TINYNV_REGENERATE_TOLERATED")) {
      FILE *f = fopen(golden, "w");
      if (f) { icd_replay_forgiven_table(pci, f); fclose(f); printf("regenerated %s\n", golden); }
      else CHECK(0, "cannot write %s", golden);
    } else {
      char *buf = NULL;
      size_t len = 0;
      FILE *mem = open_memstream(&buf, &len);
      if (mem) {
        icd_replay_forgiven_table(pci, mem);
        fclose(mem);
        FILE *f = fopen(golden, "r");
        if (!f) CHECK(0, "%s is missing; run with TINYNV_REGENERATE_TOLERATED=1 once and read the diff", golden);
        else {
          char *want = calloc(1, len + 4096);
          size_t got = fread(want, 1, len + 4095, f);
          fclose(f);
          CHECK(got == len && !memcmp(want, buf, len),
                "the places where reads are forgiven have changed; run with TINYNV_REGENERATE_TOLERATED=1 and read the diff");
          free(want);
        }
        free(buf);
      }
    }
  }

  CHECK(!rc, "bring-up failed");
  CHECK(!s.divergences, "%zu divergences against the recording", s.divergences);
  CHECK(!s.skipped_writes, "%zu recorded writes were never issued", s.skipped_writes);
  int faithful = tinynv_is_faithful();
  if (have_fw && faithful) {


    CHECK(s.skipped == 0, "faithful mode forgave %zu reads; it is supposed to make every one the oracle makes", s.skipped);
    CHECK(s.forgiven_readbacks == 0, "faithful mode forgave %zu read-backs", s.forgiven_readbacks);
  }
  if (have_fw) {
    CHECK(!sw, "software init failed");
    CHECK(!cot, "the chain of trust did not complete");
    CHECK(!hw, "gsp-rm did not report itself up");
    CHECK(!obj, "the object tree was not created");
    CHECK(g.gsp.nengines > 0, "gsp-rm reported no engines");
    CHECK(!chan, "the channel was not created");
    CHECK(!grc, "the graphics context was not set up");
    CHECK(!cli, "the working client was not opened");
    CHECK(!q, "the work channels were not created");

    CHECK(s.ngaps == 0, "expected no declared gaps, got %zu", s.ngaps);
    if (!faithful && !g_self)
      CHECK(s.skipped == (size_t)TOLERATED_READS, "%zu reads were forgiven, not the %d the page table walks account for",
            s.skipped, TOLERATED_READS);

    for (size_t i = 0; i < s.nforgiven && i < 64; i++)
      if (!g_self) CHECK(s.forgiven_res[i] == 1, "an operation was forgiven on bar %d, not the video memory window", s.forgiven_res[i]);

    CHECK(s.forgiven_readbacks == 0, "%zu forgiven reads were the only read-back of a write to that place",
          s.forgiven_readbacks);
    CHECK(s.gap_ops == GAP_OPS, "declared gaps cover %zu operations, not %d", s.gap_ops, GAP_OPS);
  } else {
    CHECK(s.ngaps == 0, "a run that never got to the gap declared %zu", s.ngaps);
  }


  if (g_self) {
    CHECK(icd_self_replay_skips_valid(&s, fingerprint),
          "the self-recorded trace skipped a read without evidence that it was timed, or exceeded the recorded detail limit");
    for (size_t i = 0; i < s.nforgiven && i < 64; i++)
      CHECK(s.forgiven_res[i] == -1 && s.forgiven_off[i] == 0x4 && !s.forgiven_is_bar_query[i],
            "a libicuda recording forgave something other than the start-up wait's PCI_COMMAND check: %s %d at %#llx",
            s.forgiven_is_bar_query[i] ? "the query of bar" : "res", s.forgiven_res[i], (unsigned long long)s.forgiven_off[i]);
    CHECK(s.skipped == s.nforgiven, "%zu operations stepped over, %zu of them forgiven reads", s.skipped, s.nforgiven);
  }

  size_t floor = have_fw ? (g_self ? 12 : 286000) : 12;
  CHECK(s.ops_done >= floor, "only %zu recorded operations were reproduced, expected at least %zu", s.ops_done, floor);

  if (!rc) tinynv_gpu_close(&g);
  icd_close(pci);
  printf(fails ? "%d checks failed\n" : "all checks passed\n", fails);
  return fails ? 1 : 0;
}
