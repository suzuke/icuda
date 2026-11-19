// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/lost.c: the driver's half only (the tinynv_gpu_* wrappers).
// Audit: docs/audit/A-B-transport-teardown.md (src/lost.c: keep, fix M1 L3 L4). The classification itself was ported
// in phase 1a as libicuda/src/lost.c (icd_lost_*), with M1, L3 and L4 fixed there; this file only maps macuda's
// gpu-level names onto it, so the driver's call sites stay as they were.
// Port (phase 1b skeleton): tinynv_gpu_rescue (lost.c:34-37) and the rescue at the latch (lost.c:57) are DELETED:
// icudad, the session's owner, clears bus mastering when the session ends (design.zh-TW.md, decided 1).
#include "gpu.h"
#include "tinynv_internal.h"

// A gpu with no session (never opened: a test's hand-built tinynv_gpu_t) is not lost, as macuda's checks on a NULL pci
// answered (lost.c:28, :70, :86); libicuda's latch is asked only once there is a device behind it.
static int no_session(tinynv_gpu_t *g) { return !g->lost.dev; }

int tinynv_gpu_lost_fail(tinynv_gpu_t *g) {
  // port: with the session's own cause, so the failure that ended it is not overwritten by this line
  char why[256] = "";
  if (!no_session(g) && icd_state(g->lost.dev, why, sizeof why) == ICD_ST_OK) why[0] = 0;
  return tinynv_fail("the gpu is lost (%s%s%s): nothing more is submitted to it or waited for", icd_lost_name(tinynv_gpu_lost(g)),
                     why[0] ? ": " : "", why);
}

int tinynv_gpu_note_transport(tinynv_gpu_t *g, const char *found_by) {
  return no_session(g) ? 0 : icd_lost_note_transport(&g->lost, found_by);
}

int tinynv_gpu_lose(tinynv_gpu_t *g, const char *found_by, int b0_all_ones) {
  return no_session(g) ? 0 : icd_lost_classify(&g->lost, found_by, b0_all_ones);
}

int tinynv_gpu_probe(tinynv_gpu_t *g, const char *found_by) {
  if (no_session(g)) return 0;
  return icd_lost_probe(&g->lost, found_by) == ICD_OK ? 0 : tinynv_gpu_lost_fail(g);
}
