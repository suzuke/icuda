// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/lost.c: the driver's half only (the tinynv_gpu_* wrappers).


// The classification itself was ported in phase 1a as libicuda/src/lost.c (icd_lost_*)
#include "gpu.h"
#include "tinynv_internal.h"


static int no_session(tinynv_gpu_t *g) { return !g->lost.dev; }

int tinynv_gpu_lost_fail(tinynv_gpu_t *g) {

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
