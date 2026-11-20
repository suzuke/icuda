// Written for module D (D-H3, the submit half): a submission is three steps - the ring entry and the write pointer
// written (staged), one read of the pointer back as the fence, then the doorbell - and every step can fail on iCuda's
// transport while the session survives. A ring entry or pointer write that did not land must not be staged as though it
// had; a fence read that does not say what was just written must not ring the doorbell anyway, because a doorbell on
// top of an unordered pointer announces whatever bytes the slot held before.
// Real submit.c, on libicuda's null device (RPC windows: every access is a message) with test-side wrappers that refuse
// one write or answer one read wrongly, and count the doorbells.
//
// PRE-REGISTERED (before the fix): a refused ring-entry write and a refused pointer write are staged anyway (rc 0, one
// staged), and a fence read that comes back one off rings the doorbell after a warning. Three arms fail; the control
// passes on both builds.
// PRE-REGISTERED (verifier, 2026-11-20): after the mismatched fence, a later stage and ring on the queue go ahead and
// ring a doorbell (2 checks fail); with the submit path latching itself broken, nothing is staged or rung.
#include "gpu.h"
#include "gsp.h"
#include "submit.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static const struct icd_bar_ops *null_win;
static uint64_t refuse_wr_at = ~0ull, skew_rd_at = ~0ull;
static int doorbells;
static int w_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  int rc = null_win->rd(b, off, dst, n);
  if (rc == ICD_OK && off == skew_rd_at && n == 4) { uint32_t v; memcpy(&v, dst, 4); v += 1; memcpy(dst, &v, 4); }
  return rc;
}
static int w_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  if (off == refuse_wr_at) return icd_fail(ICD_REFUSED, "test: status 1 for the write");
  if (b->index == 0 && off == TINYNV_DOORBELL) doorbells++;
  return null_win->wr(b, off, src, n);
}
static struct icd_bar_ops wrapped;

#define FIFO_PA 0x100000ull
#define FIFO_VA 0x40000000ull
#define GPPUT 0x200000ull
static tinynv_gpu_t g;
static tinynv_queue_t q;
static tinynv_paddr_range_t range = {FIFO_PA, 0x10000};

static void open_gpu(void) {
  memset(&g, 0, sizeof g);
  icd_dev_t *d;
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK || icd_bar_open(d, 0, 0, 0, &g.dev.mmio) != ICD_OK ||
      icd_bar_open(d, 1, 0, 0, &g.dev.vram) != ICD_OK) {
    printf("null device: %s\n", icd_last_error());
    exit(2);
  }
  g.dev.pci = d;
  null_win = g.dev.mmio.ops;
  wrapped = *null_win;
  wrapped.rd = w_rd;
  wrapped.wr = w_wr;
  wrapped.rd_issue = NULL;   // answered at issue by rd, so the skew reaches the split read too
  g.dev.mmio.ops = g.dev.vram.ops = &wrapped;
  icd_lost_init(&g.lost, d, &g.dev.mmio);
  g.gsp.fifo_mem = (tinynv_vmap_t){.va = FIFO_VA, .size = 0x10000, .nranges = 1, .ranges = &range};
  q = (tinynv_queue_t){.token = 7, .entries = 16, .ring_va = FIFO_VA, .gpput_off = GPPUT};
  refuse_wr_at = skew_rd_at = ~0ull;
  doorbells = 0;
}

int main(void) {
  { // the control: nothing refused, the pointer reads back as written, one doorbell
    open_gpu();
    CHECK(!tinynv_submit_stage(&g, &q, 0x1000, 8), "control: stage: %s", tinynv_last_error());
    CHECK(!tinynv_submit_ring(&g) && doorbells == 1, "control: ring rc, %d doorbells: %s", doorbells, tinynv_last_error());
    icd_close(g.dev.pci);
  }
  { // the ring entry's write did not land
    open_gpu();
    refuse_wr_at = FIFO_PA + 0 * 8;
    int rc = tinynv_submit_stage(&g, &q, 0x1000, 8);
    CHECK(rc == -1, "ring entry: a refused ring-entry write was staged anyway (rc %d)", rc);
    CHECK(g.nstaged == 0, "ring entry: %d staged after the refused write", g.nstaged);
    rc = tinynv_submit_ring(&g);
    CHECK(rc == -1 && doorbells == 0, "ring entry: the ring rang %d doorbells after the refused write (rc %d)", doorbells, rc);
    icd_close(g.dev.pci);
  }
  { // the write pointer's write did not land
    open_gpu();
    refuse_wr_at = FIFO_PA + GPPUT;
    int rc = tinynv_submit_stage(&g, &q, 0x1000, 8);
    CHECK(rc == -1 && g.nstaged == 0, "pointer: a refused pointer write was staged anyway (rc %d, %d staged)", rc, g.nstaged);
    icd_close(g.dev.pci);
  }
  { // the fence read comes back, from a live session, one off what was just written: no doorbell
    open_gpu();
    CHECK(!tinynv_submit_stage(&g, &q, 0x1000, 8), "fence: stage: %s", tinynv_last_error());
    skew_rd_at = FIFO_PA + GPPUT;
    int rc = tinynv_submit_ring(&g);
    CHECK(rc == -1, "fence: a mismatched fence read did not fail the submission (rc %d)", rc);
    CHECK(doorbells == 0, "fence: %d doorbells rang on top of a fence read that did not match", doorbells);
    CHECK(strstr(tinynv_last_error(), "write pointer") != NULL, "fence: the failure does not say what mismatched: %s", tinynv_last_error());
    CHECK(!g.ring_pending && !g.ring_n, "fence: the announcement is left pending (%d, %d)", g.ring_pending, g.ring_n);
    // (verifier, 2026-11-20) the failed batch's entry and pointer are still written: a later doorbell on the queue would
    // announce them. The submit path latches itself broken, so there is no later doorbell, whoever calls it.
    skew_rd_at = ~0ull;
    rc = tinynv_submit_stage(&g, &q, 0x2000, 8);
    int rc2 = tinynv_submit_ring(&g);
    CHECK(rc == -1 && rc2 == -1 && doorbells == 0, "fence: a later submission went ahead (stage %d, ring %d, %d doorbells), "
          "announcing the failed batch's entry with it", rc, rc2, doorbells);
    CHECK(g.submit_broken && strstr(tinynv_last_error(), "stopped") != NULL, "fence: the path is not latched broken: %s",
          tinynv_last_error());
    icd_close(g.dev.pci);
  }
  { // (2026-11-20) a stage that fails behind an announcement in flight: the path latches broken, nothing rings, and the
    // fence read's reply is taken (dropped), not left owed on a session that is still alive
    open_gpu();
    CHECK(!tinynv_submit_stage(&g, &q, 0x1000, 8) && !tinynv_submit_ring_send(&g) && g.ring_pending,
          "owed: the first announcement did not go out: %s", tinynv_last_error());
    tinynv_queue_t none = q;
    none.entries = 0;   // "this channel has no ring": a refusal that leaves the session alive
    int rc = tinynv_submit_stage(&g, &none, 0x2000, 8);
    CHECK(rc == -1 && g.submit_broken && !g.ring_pending && doorbells == 0, "owed: rc %d, broken %d, pending %d, %d doorbells",
          rc, g.submit_broken, g.ring_pending, doorbells);
    CHECK(g.ring_tok.state == 0 && icd_state(g.dev.pci, NULL, 0) == ICD_ST_OK,
          "owed: the fence read's reply is left untaken (token state %d) or the session latched (%d)", g.ring_tok.state,
          icd_state(g.dev.pci, NULL, 0));
    icd_close(g.dev.pci);
  }
  printf(fails ? "%d of %d checks failed\n" : "submit failures: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
