// Written for the port (phase 1b skeleton; libicuda/docs/port-status.md): not from macuda.
//
// The driver does not drop a transport failure. On libicuda's null device (RPC windows) with a test-side wrapper that
// refuses chosen accesses, the way TinyGPU answers status 1, and on a counting mock device:
//   1. TINYNV_TENSOR_UNLOCK set: tinynv_gpu_open fails before ANY device op (the mock counts them); "0" and empty are off
//   2. a refused register write, and a refused read: the driver latches the session (nv_dead), names the access in
//      tinynv_last_error, and a later failure does not overwrite that first cause
//   3. a poll on the session after that ends at once
//   4. a refused doorbell: tinynv_submit_ring_complete fails instead of returning 0
//   5. a refused BAR restore: tinynv_dev_restore_decode returns -1, not 1 ("restored")
//   6. a refused config read ends the reset poll at once (tinynv_dev_reset_cold), not at its 10 s deadline
#include "dev.h"
#include "gpu.h"
#include "gsp.h"
#include "nv_regs.h"
#include "submit.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

// ---- 1. the fp8 cut, on a mock whose every op is counted ----
static int nops;
static int m_cfg_rd(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t *v) { (void)d; (void)o; (void)s; *v = 0; nops++; return ICD_REFUSED; }
static int m_cfg_wr(icd_dev_t *d, uint32_t o, uint32_t s, uint32_t v) { (void)d; (void)o; (void)s; (void)v; nops++; return ICD_REFUSED; }
static int m_bar_info(icd_dev_t *d, int b, uint64_t *x, uint64_t *y) { (void)d; (void)b; (void)x; (void)y; nops++; return ICD_REFUSED; }
static int m_bar_open(icd_dev_t *d, int b, uint64_t o, uint64_t s, icd_bar_t *w) { (void)d; (void)b; (void)o; (void)s; (void)w; nops++; return ICD_REFUSED; }
static int m_dma_alloc(icd_dev_t *d, size_t s, icd_dma_t *o) { (void)d; (void)s; (void)o; nops++; return ICD_REFUSED; }
static void m_dma_free(icd_dev_t *d, icd_dma_t *o) { (void)d; (void)o; nops++; }
static int m_dev(icd_dev_t *d) { (void)d; nops++; return ICD_REFUSED; }
static int m_quiesce(icd_dev_t *d) { (void)d; nops++; return ICD_BM_UNKNOWN; }
static void m_close(icd_dev_t *d) { (void)d; nops++; }
static const struct icd_dev_ops counting_ops = {m_cfg_rd, m_cfg_wr, m_bar_info, m_bar_open, m_dma_alloc, m_dma_free,
                                                m_dev, m_quiesce, m_dev, m_close, NULL, NULL};

static void fp8_cut(void) {
  static icd_dev_t mock;
  static tinynv_gpu_t g;
#ifdef ICUDA_TENSOR_UNLOCK
  const char *on[] = {"yes", "00"}, *off[] = {"0", "1", ""};
#else
  const char *on[] = {"1", "yes", "00"}, *off[] = {"0", ""};
#endif
  for (size_t i = 0; i < sizeof on / sizeof *on; i++) {
    mock = (icd_dev_t){.ops = &counting_ops, .name = "mock", .gen = atomic_load(&icd_proc_gen), .owner = getpid(),
                       .timeout_ms = ICD_TIMEOUT_DEFAULT_MS};
    nops = 0;
    setenv("TINYNV_TENSOR_UNLOCK", on[i], 1);
    int rc = tinynv_gpu_open(&g, &mock);
    CHECK(rc == -1 && nops == 0, "TINYNV_TENSOR_UNLOCK=%s: open returned %d after %d device ops (want -1 after none)", on[i], rc, nops);
#ifdef ICUDA_TENSOR_UNLOCK
    CHECK(strstr(tinynv_last_error(), "TINYNV_TENSOR_UNLOCK") && strstr(tinynv_last_error(), "must be 0 or 1"),
          "TINYNV_TENSOR_UNLOCK=%s: invalid value refused: %s", on[i], tinynv_last_error());
#else
    CHECK(strstr(tinynv_last_error(), "TINYNV_TENSOR_UNLOCK") && strstr(tinynv_last_error(), "not in libicuda"),
          "TINYNV_TENSOR_UNLOCK=%s: refused by name: %s", on[i], tinynv_last_error());
#endif
  }
  // the control: off, the open goes on to the device (whose first op is refused), so the counter does count
  for (size_t i = 0; i < sizeof off / sizeof *off; i++) {
    mock = (icd_dev_t){.ops = &counting_ops, .name = "mock", .gen = atomic_load(&icd_proc_gen), .owner = getpid(),
                       .timeout_ms = ICD_TIMEOUT_DEFAULT_MS};
    nops = 0;
    setenv("TINYNV_TENSOR_UNLOCK", off[i], 1);
    int rc = tinynv_gpu_open(&g, &mock);
    CHECK(rc == -1 && nops > 0 && !strstr(tinynv_last_error(), "TINYNV_TENSOR_UNLOCK"),
          "TINYNV_TENSOR_UNLOCK='%s' is off: the open reached the device (%d ops; %s)", off[i], nops, tinynv_last_error());
  }
  unsetenv("TINYNV_TENSOR_UNLOCK");
}

// ---- a window on the null device that refuses one offset, as TinyGPU's status 1 does ----
static const struct icd_bar_ops *null_win;
static uint64_t refuse_rd_at = ~0ull, refuse_wr_at = ~0ull;
static int r_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  return off == refuse_rd_at ? icd_fail(ICD_REFUSED, "test: status 1 for the read") : null_win->rd(b, off, dst, n);
}
static int r_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  return off == refuse_wr_at ? icd_fail(ICD_REFUSED, "test: status 1 for the write") : null_win->wr(b, off, src, n);
}
static struct icd_bar_ops refusing;

static icd_dev_t *open_refusing(icd_bar_t *bar0) {
  icd_dev_t *d;
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK || icd_bar_open(d, 0, 0, 0, bar0) != ICD_OK) {
    printf("null device: %s\n", icd_last_error());
    exit(2);
  }
  null_win = bar0->ops;
  refusing = *null_win;
  refusing.rd = r_rd;
  refusing.wr = r_wr;
  refusing.rd_issue = NULL;   // answered at issue by rd, so the refusal reaches a split read too
  bar0->ops = &refusing;
  refuse_rd_at = refuse_wr_at = ~0ull;
  return d;
}

static void refused_mmio(int write) {
  const char *what = write ? "write" : "read";
  static tinynv_dev_t dev;
  memset(&dev, 0, sizeof dev);
  dev.pci = open_refusing(&dev.mmio);
  CHECK(!nv_dead(dev.pci), "%s: a fresh session is not dead", what);
  if (write) {
    refuse_wr_at = NV_PMC_BOOT_0;
    tinynv_wr32(&dev, NV_PMC_BOOT_0, 1);
  } else {
    refuse_rd_at = NV_PMC_BOOT_0;
    uint32_t v = tinynv_rd32(&dev, NV_PMC_BOOT_0);
    CHECK(v == 0xffffffffu, "a refused read reads all ones (%#x)", v);
  }
  char why[256] = "";
  CHECK(nv_dead(dev.pci) && icd_state(dev.pci, why, sizeof why) == ICD_ST_LOST, "a refused register %s latches the session (%s)",
        what, why);
  CHECK(strstr(tinynv_last_error(), what) && strstr(tinynv_last_error(), "refused") && strstr(tinynv_last_error(), "bar 0 + 0x0:"),
        "tinynv_last_error names the refused %s: %s", what, tinynv_last_error());
  // a later failing access does not overwrite the first cause
  tinynv_fail("the caller's own message");
  (void)tinynv_rd32(&dev, 0x100);
  // (module D, the error slot: the caller's message carries THIS session's first failure after it, exactly - not a
  // prefix match, which would pass a message carrying a closed session's cause or appended twice)
  {
    char want[640];
    snprintf(want, sizeof want, "the caller's own message [the session's first failure: %s]", why);
    CHECK(!strcmp(tinynv_last_error(), want), "a later access left the error alone, with this session's cause after it: %s",
          tinynv_last_error());
  }
  double t0 = tinynv_now_s();
  int rc = tinynv_wait_reg(&dev, NV_PMC_BOOT_0, 0xffffffffu, 0x1234, 10000, "the test's poll");
  CHECK(rc && tinynv_now_s() - t0 < 1.0, "%s: a poll on the latched session ends at once", what);
  icd_close(dev.pci);
}

static void refused_doorbell(void) {
  static tinynv_gpu_t g;
  memset(&g, 0, sizeof g);
  g.dev.pci = open_refusing(&g.dev.mmio);
  icd_lost_init(&g.lost, g.dev.pci, &g.dev.mmio);
  static tinynv_queue_t q = {.token = 7};
  g.ring_pending = 1;
  g.ring_n = 1;
  g.ring_q[0] = &q;
  g.ring_tok_rc = ICD_EINVAL;     // no split read was issued: nothing is taken
  g.ring_want = 0xffffffffu;      // and nothing compared
  g.submit_checked = 4;
  refuse_wr_at = TINYNV_DOORBELL;
  int rc = tinynv_submit_ring_complete(&g);
  CHECK(rc == -1 && nv_dead(g.dev.pci), "a refused doorbell fails the submission (rc %d)", rc);
  CHECK(strstr(tinynv_last_error(), "the gpu is lost") && strstr(tinynv_last_error(), "refused"),
        "and says it was the doorbell's write: %s", tinynv_last_error());
  icd_close(g.dev.pci);
}

// ---- the config side: a null device whose config ops refuse chosen offsets ----
static const struct icd_dev_ops *null_ops;
static struct icd_dev_ops cfg_refusing;
static uint32_t refuse_cfg_wr_at = ~0u, refuse_cfg_rd_at = ~0u;
static int c_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  return off == refuse_cfg_wr_at ? icd_fail(ICD_REFUSED, "test: status 1 for the config write") : null_ops->cfg_wr(d, off, size, v);
}
static int c_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  if (off == refuse_cfg_rd_at) { *v = 0xffffffffu; return icd_fail(ICD_REFUSED, "test: status 1 for the config read"); }
  return null_ops->cfg_rd(d, off, size, v);
}
static uint32_t refuse_rd_after_reset = ~0u;
static unsigned long nresets;
static int c_reset(icd_dev_t *d) {
  nresets++;
  int rc = null_ops->reset(d);
  refuse_cfg_rd_at = refuse_rd_after_reset;   // from the reset on, as a function that never comes back
  return rc;
}
static icd_dev_t *open_cfg_refusing(void) {
  icd_dev_t *d;
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK) { printf("null device: %s\n", icd_last_error()); exit(2); }
  null_ops = d->ops;
  cfg_refusing = *null_ops;
  cfg_refusing.cfg_wr = c_wr;
  cfg_refusing.cfg_rd = c_rd;
  cfg_refusing.reset = c_reset;
  d->ops = &cfg_refusing;
  refuse_cfg_wr_at = refuse_cfg_rd_at = refuse_rd_after_reset = ~0u;
  return d;
}

static void refused_restore(void) {
  static tinynv_dev_t dev;
  memset(&dev, 0, sizeof dev);
  dev.pci = open_cfg_refusing();
  CHECK(icd_bar_open(dev.pci, 0, 0, 0, &dev.mmio) == ICD_OK, "BAR0");
  // the snapshot says BAR0 was 0xf0000000 and decode was on; the null device reads zeros, so the windows look cleared
  dev.cfg_saved = 1;
  dev.cfg_cmd = 0x6;
  dev.cfg_bars[0] = 0xf0000000u;
  refuse_cfg_wr_at = 0x10;
  int rc = tinynv_dev_restore_decode(&dev);
  CHECK(rc == -1, "a refused BAR restore is a failure (%d, want -1): %s", rc, tinynv_last_error());
  // the control: nothing refused, the restore takes and says so
  refuse_cfg_wr_at = ~0u;
  rc = tinynv_dev_restore_decode(&dev);
  uint32_t b0 = 0;
  icd_cfg_rd(dev.pci, 0x10, 4, &b0);
  CHECK(rc == 1 && b0 == 0xf0000000u, "the same restore with nothing refused takes (%d, BAR0 %#x)", rc, b0);
  icd_close(dev.pci);
}

static void refused_reset_poll(void) {
  static tinynv_dev_t dev;
  memset(&dev, 0, sizeof dev);
  dev.pci = open_cfg_refusing();
  CHECK(icd_bar_open(dev.pci, 0, 0, 0, &dev.mmio) == ICD_OK, "BAR0");
  dev.cfg_saved = 1;
  dev.cfg_cmd = 0x6;
  // vendor/device reads are refused from the reset on: the poll for the card's return must end on the first one
  refuse_rd_after_reset = 0x00;
  nresets = 0;
  double t0 = tinynv_now_s();
  int rc = tinynv_dev_reset_cold(&dev);
  double took = tinynv_now_s() - t0;
  CHECK(rc == -1 && took < 1.0, "a refused config read ends the reset at once (rc %d, %.2f s): %s", rc, took, tinynv_last_error());
  CHECK(nresets == 1 && strstr(tinynv_last_error(), "come back from its reset") && strstr(tinynv_last_error(), "refused"),
        "in the poll after the reset (%lu resets), and says it was refused: %s", nresets, tinynv_last_error());
  icd_close(dev.pci);
}

int main(void) {
  fp8_cut();
  refused_mmio(1);
  refused_mmio(0);
  refused_doorbell();
  refused_restore();
  refused_reset_poll();
  printf(fails ? "transport failures in the driver: %d of %d checks failed\n"
               : "transport failures in the driver: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
