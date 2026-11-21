// Written for iCuda (docs/boot-trace.zh-TW.md): the recorder (libicuda/src/pci_record.c) against a session on mock_tg
// through icudad - the card's path with a fake card - and its trace replayed by the replay backend.
//   usage: test_record <icudad socket> <scratch directory>      (test/record-roundtrip.sh starts mock_tg and icudad)
// The cases:
//   seed      a GA106's identity into the mock's registers, in a session of its own, unrecorded (mock state persists)
//   record    every kind of op (config, bar query, register reads and writes, a coalesced poll, a split read, a DMA
//             buffer the "device" writes into and the driver reads through its view, a reset) and then the bring-up's
//             real open and close (tinynv_gpu_open / tinynv_gpu_close), recorded; finished by icd_record_finish
//   replay    the same sequence on the replay: every value the driver sees is the one it saw recording (the host
//             memory the device wrote included: the half a recorder on the socket cannot see), 0 divergences, nothing
//             stepped over, every recorded operation reproduced
//   diverge   one recorded write's hash changed: the replay must count a divergence; one blob byte changed: the
//             trace's self-test must refuse it
//   bounds    ICUDA_RECORD_MAX_MB=1 and more than 1 MB read: the recording stops, no file is left, the reads still
//             return the card's bytes; a prefix whose trace exists is refused
//   atomic    a recorder killed by a signal (through the crash handler) leaves only .part files; one that exits
//             normally without finishing is finished by atexit
//   env       tinynv_init records when ICUDA_RECORD is set, and not at all when it is not
#include "gpu.h"
#include "icuda_record.h"
#include "icuda_replay.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
static const char *g_sock, *g_dir;

static int exists(const char *prefix, const char *ext) {
  char p[1100];
  snprintf(p, sizeof(p), "%s%s", prefix, ext);
  return access(p, F_OK) == 0;
}

// what an Ampere's boot firmware leaves for the open to read (test_open_null's seed), and no resident firmware
static void seed(void) {
  icd_dev_t *d;
  if (icd_open_tinygpu(g_sock, &d) != ICD_OK) { CHECK(0, "seed: open %s: %s", g_sock, icd_last_error()); return; }
  icd_bar_t r;
  int rc = icd_bar_open(d, 0, 0, 0, &r);
  rc |= icd_wr32(&r, NV_PMC_BOOT_0, 0x196000a1u);
  rc |= icd_wr32(&r, NV_PMC_BOOT_42, NV_SET(NV_PMC_BOOT_42, ARCHITECTURE, 0x17) | NV_SET(NV_PMC_BOOT_42, IMPLEMENTATION, 6));
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK,
                 NV_SET(NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, READ_PROTECTION_LEVEL0, 1));
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0), 0xff);
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, 8192);
  rc |= icd_wr32(&r, NV_PFB_PRI_MMU_WPR2_ADDR_HI, 0);
  rc |= icd_fence(d);
  CHECK(rc == ICD_OK, "seed: the registers written (%d)", rc);
  icd_close(d);
}

// The sequence, run once on the mock (recording, dev_side set: the "device" writes into the DMA buffer) and once on
// the replay. What the driver saw goes into seen[]: the two runs must see the same.
#define NSEEN 16
#define GSP_BYTES "gsp-rm wrote this into host memory"
static int sequence(icd_dev_t *d, int dev_side, uint64_t seen[NSEEN], int with_open) {
  uint32_t v = 0;
  int rc = 0, k = 0;
  rc |= icd_cfg_rd(d, 0x00, 4, &v); seen[k++] = v;
  rc |= icd_cfg_wr(d, 0x04, 2, 0x0006);
  rc |= icd_cfg_rd(d, 0x04, 2, &v); seen[k++] = v;
  uint64_t base = 0, size = 0;
  rc |= icd_bar_info(d, 1, &base, &size); seen[k++] = base ^ size;
  icd_bar_t m;
  rc |= icd_bar_open(d, 0, 0, 0, &m);
  rc |= icd_wr32(&m, 0x1000, 0xfeedf00du);
  for (int i = 0; i < 3; i++) { rc |= icd_rd32(&m, 0x1000, &v); seen[k] = v; }   // a poll: one line, x3
  k++;
  uint8_t blk[64];
  rc |= icd_rd(&m, 0x2000, blk, sizeof(blk)); seen[k++] = blk[0] | (uint64_t)blk[63] << 8;
  icd_tok_t t;
  rc |= icd_rd_issue(&m, NV_PMC_BOOT_0, 4, &t);
  rc |= icd_wr32(&m, 0x1004, 1);   // posted after the issue: the split read's value is as of the issue
  rc |= icd_rd_take(&m, &t, &v, 4); seen[k++] = v;
  icd_dma_t dma;
  rc |= icd_dma_alloc(d, 0x3000, &dma);
  seen[k++] = dma.npages ? dma.pages[0] : 0;
  if (dev_side && dma.va) memcpy((uint8_t *)dma.va + 0x1100, GSP_BYTES, sizeof(GSP_BYTES));   // not through the view
  char got[sizeof(GSP_BYTES)] = "";
  rc |= icd_rd(&dma.view, 0x1100, got, sizeof(got));
  seen[k++] = !memcmp(got, GSP_BYTES, sizeof(GSP_BYTES));
  rc |= icd_wr32(&dma.view, 0x40, 0x12345678u);
  rc |= icd_rd32(&dma.view, 0x40, &v); seen[k++] = v;
  rc |= icd_reset(d);
  icd_dma_free(d, &dma);
  if (with_open) {
    static tinynv_gpu_t g;
    int o = tinynv_gpu_open(&g, d);
    seen[k++] = (uint64_t)o;
    if (o) printf("  gpu_open: %s\n", tinynv_last_error());
    else { seen[k++] = g.dev.chip_id ^ g.dev.vram_size; seen[k++] = (uint64_t)tinynv_gpu_close(&g); }
  }
  return rc;
}

static void record_and_replay(void) {
  char pre[1100];
  snprintf(pre, sizeof(pre), "%s/rt", g_dir);
  icd_dev_t *d;
  if (icd_open_tinygpu(g_sock, &d) != ICD_OK) { CHECK(0, "open %s: %s", g_sock, icd_last_error()); return; }
  const struct icd_dev_ops *backend = d->ops;
  CHECK(icd_record_start(d, pre, "test_record") == ICD_OK, "record start: %s", icd_last_error());
  CHECK(d->ops != backend && icd_record_active(), "recording: the session's ops are the recorder's");
  CHECK(exists(pre, ".trace.part") && !exists(pre, ".trace"), "while recording only the .part files exist");
  uint64_t rec[NSEEN] = {0}, rep[NSEEN] = {0};
  int rc = sequence(d, 1, rec, 1);
  CHECK(rc == ICD_OK, "the sequence on the mock through the recorder (%d): %s", rc, icd_last_error());
  CHECK(rec[7] == 1, "the bytes the device wrote are what the driver read through the view");
  CHECK(icd_record_finish() == ICD_OK, "finish: %s", icd_last_error());
  CHECK(icd_record_finish() != ICD_OK, "a second finish is refused");
  icd_close(d);
  CHECK(exists(pre, ".trace") && exists(pre, ".blob") && !exists(pre, ".trace.part") && !exists(pre, ".blob.part"),
        "finished: .trace and .blob under their names, no .part left");
  struct stat st;
  char tp[1100];
  snprintf(tp, sizeof(tp), "%s.trace", pre);
  CHECK(!stat(tp, &st) && (st.st_mode & 077) == 0, "the trace is private to its owner (mode %o)", st.st_mode & 0777);
  CHECK(icd_replay_selftest(pre, stdout) == 0, "the trace parses and every read matches its blob");

  icd_dev_t *r;
  if (icd_open_replay(pre, &r) != ICD_OK) { CHECK(0, "replay open: %s", icd_last_error()); return; }
  CHECK(r->caps & ICD_CAP_LIVE, "a live recording replays as a live device");
  rc = sequence(r, 0, rep, 1);
  icd_replay_stats_t s;
  icd_replay_stats(r, &s);
  printf("replay: %zu of %zu recorded operations reproduced, %zu stepped over, %zu divergences%s%s\n", s.ops_done, s.total,
         s.skipped, s.divergences, s.divergences ? "; first: " : "", s.divergences ? s.first : "");
  CHECK(rc == ICD_OK, "the sequence on the replay (%d)", rc);
  for (int i = 0; i < NSEEN; i++) CHECK(rec[i] == rep[i], "value %d: recorded %#llx, replayed %#llx", i, (unsigned long long)rec[i], (unsigned long long)rep[i]);
  CHECK(rep[7] == 1, "the replay hands back the host memory the device wrote (recorded through the view)");
  CHECK(s.divergences == 0 && s.skipped == 0 && s.skipped_writes == 0, "0 divergences, nothing stepped over");
  CHECK(s.ops_done == s.total && s.total > 30, "every recorded operation reproduced (%zu of %zu)", s.ops_done, s.total);
  icd_close(r);

  // must diverge: the last register write's hash changed by one
  char cmd[4000], alt[1100];
  snprintf(alt, sizeof(alt), "%s/alt", g_dir);
  snprintf(cmd, sizeof(cmd),
           "awk -v n=$(grep -n '^mmiow ' '%s.trace' | tail -1 | cut -d: -f1) 'NR == n { h = $5; d = substr(h, length(h)); "
           "$5 = substr(h, 1, length(h) - 1) (d == \"0\" ? \"1\" : \"0\") } { print }' '%s.trace' > '%s.trace' && cp '%s.blob' '%s.blob'",
           pre, pre, alt, pre, alt);
  CHECK(system(cmd) == 0, "made the altered copy");
  if (icd_open_replay(alt, &r) == ICD_OK) {
    memset(rep, 0, sizeof(rep));
    sequence(r, 0, rep, 1);
    icd_replay_stats(r, &s);
    printf("altered write: %zu divergences; first: %s\n", s.divergences, s.divergences ? s.first : "-");
    CHECK(s.divergences >= 1, "a recorded write changed by one hash digit is a divergence");
    icd_close(r);
  } else CHECK(0, "the altered trace opens: %s", icd_last_error());
  // a blob byte flipped: only the self-test sees it (the replay serves the bytes it has)
  snprintf(cmd, sizeof(cmd), "cp '%s.trace' '%s.trace' && perl -e 'local $/; $_ = <STDIN>; substr($_, 7, 1) ^= chr(1); print' < '%s.blob' > '%s.blob'",
           pre, alt, pre, alt);
  CHECK(system(cmd) == 0, "made the flipped blob");
  CHECK(icd_replay_selftest(alt, NULL) != 0, "a blob with one bit flipped fails the self-test");
}

static void bounds(void) {
  char pre[1100];
  snprintf(pre, sizeof(pre), "%s/cap", g_dir);
  icd_dev_t *d;
  if (icd_open_tinygpu(g_sock, &d) != ICD_OK) { CHECK(0, "open: %s", icd_last_error()); return; }
  icd_bar_t m;
  icd_bar_open(d, 0, 0, 0, &m);
  static uint8_t want[3 << 20], got[3 << 20];
  CHECK(icd_rd(&m, 0x100000, want, sizeof(want)) == ICD_OK, "an unrecorded 3 MB read");
  setenv("ICUDA_RECORD_MAX_MB", "1", 1);
  CHECK(icd_record_start(d, pre, NULL) == ICD_OK, "start with a 1 MB cap: %s", icd_last_error());
  unsetenv("ICUDA_RECORD_MAX_MB");
  icd_bar_open(d, 0, 0, 0, &m);
  CHECK(icd_rd(&m, 0x100000, got, sizeof(got)) == ICD_OK && !memcmp(want, got, sizeof(got)),
        "past the cap the read still returns the card's bytes");
  CHECK(!icd_record_active() && strstr(icd_record_stopped_why(), "ICUDA_RECORD_MAX_MB"), "the recording stopped, saying why: %s",
        icd_record_stopped_why());
  CHECK(!exists(pre, ".trace") && !exists(pre, ".trace.part") && !exists(pre, ".blob.part"), "and left no file");
  CHECK(icd_wr32(&m, 0x1000, 7) == ICD_OK && icd_state(d, NULL, 0) == ICD_ST_OK, "the session goes on");
  icd_close(d);
  // never over an existing trace
  char rt[1100];
  snprintf(rt, sizeof(rt), "%s/rt", g_dir);
  if (icd_open_tinygpu(g_sock, &d) == ICD_OK) {
    CHECK(icd_record_start(d, rt, NULL) != ICD_OK && strstr(icd_last_error(), "exists already"), "an existing trace is refused: %s", icd_last_error());
    setenv("ICUDA_RECORD_MAX_MB", "0", 1);
    CHECK(icd_record_start(d, pre, NULL) != ICD_OK, "ICUDA_RECORD_MAX_MB=0 is refused");
    unsetenv("ICUDA_RECORD_MAX_MB");
    icd_close(d);
  }
}

// a child that records and then ends: by the crash handler (SIGTERM), or by exit() without finishing
static void child_ends(const char *name, int crash) {
  char pre[1100];
  snprintf(pre, sizeof(pre), "%s/%s", g_dir, name);
  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    icd_dev_t *d;
    if (icd_open_tinygpu(g_sock, &d) != ICD_OK || icd_record_start(d, pre, NULL) != ICD_OK) _exit(9);
    if (crash && icd_crash_install() != ICD_OK) _exit(8);
    uint32_t v;
    icd_cfg_rd(d, 0, 4, &v);
    if (crash) raise(SIGTERM);
    exit(0);   // the atexit finish, not icd_record_finish
  }
  int st = 0;
  waitpid(p, &st, 0);
  if (crash) {
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGTERM, "%s: the crash handler ended it (status %#x)", name, st);
    CHECK(!exists(pre, ".trace") && !exists(pre, ".blob") && exists(pre, ".trace.part"), "%s: a crashed recorder leaves only .part files", name);
  } else {
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s: exited 0 (status %#x)", name, st);
    CHECK(exists(pre, ".trace") && !exists(pre, ".trace.part") && icd_replay_selftest(pre, NULL) == 0, "%s: exit() finished the trace", name);
  }
}

// tinynv_init (once per process, so in children): ICUDA_RECORD set records, unset does not
static void env_path(const char *name, int set) {
  char pre[1100];
  snprintf(pre, sizeof(pre), "%s/%s", g_dir, name);
  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    setenv("TINYNV_SOCKET", g_sock, 1);
    if (set) setenv("ICUDA_RECORD", pre, 1); else unsetenv("ICUDA_RECORD");
    if (tinynv_init() != TINYNV_OK) _exit(9);
    _exit(icd_record_active() ? 1 : 0);
  }
  int st = 0;
  waitpid(p, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == (set ? 1 : 0), "%s: tinynv_init %s (status %#x)", name,
        set ? "records with ICUDA_RECORD set" : "does not record without ICUDA_RECORD", st);
  if (!set) CHECK(!exists(pre, ".trace.part") && !exists(pre, ".trace"), "%s: no file without ICUDA_RECORD", name);
}

int main(int argc, char **argv) {
  if (argc != 3) { fprintf(stderr, "usage: %s <icudad socket> <scratch dir>\n", argv[0]); return 2; }
  g_sock = argv[1];
  g_dir = argv[2];
  unsetenv("ICUDA_RECORD");
  unsetenv("TINYNV_START_RESET");
  seed();
  record_and_replay();
  bounds();
  child_ends("crashed", 1);
  child_ends("exited", 0);
  env_path("env-on", 1);
  env_path("env-off", 0);
  printf(fails ? "record round trip: %d of %d checks failed\n" : "record round trip: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
