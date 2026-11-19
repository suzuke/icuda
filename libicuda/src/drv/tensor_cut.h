// Written for the port (phase 1b skeleton): where the fp8 path was cut.
//
// macuda's "tensor unlock" (cuda-shim/libtinynv/src/tensor_unlock.c, tensor_unlock.h, tensor_unlock_state.h; the
// TINYNV_TENSOR_UNLOCK knob, GA10x full-rate fp8/tensor overrides through a SEC2 transaction) is NOT in libicuda: its
// audit was not completed and docs/import-plan.md keeps it out until it is reviewed by a human or rewritten ("Must be
// settled before any public release", 3). The cut sites, by their macuda 4dfe821 lines:
//   flcn.c:396        tinynv_tensor_unlock(g) after FWSEC: replaced by tinynv_tensor_unlock_cut() below
//   gpu.c:46, :163    tinynv_tensor_cleanup(g): removed (nothing is ever pending)
//   gpu.c:74-87       the cold-reset retry for a pending tensor transaction: removed
//   gpu.h:26-31       the `tensor` state in tinynv_gpu_t: removed
// With the knob unset the boot is what macuda's was with it unset. With it set at all, the boot fails with the reason,
// rather than silently running without what was asked for.
#ifndef TINYNV_TENSOR_CUT_H
#define TINYNV_TENSOR_CUT_H
#include "tinynv_internal.h"
#include <stdlib.h>

static inline int tinynv_tensor_unlock_cut(void) {
  if (!getenv("TINYNV_TENSOR_UNLOCK")) return 0;
  return tinynv_fail("TINYNV_TENSOR_UNLOCK is set, but the tensor unlock (fp8) path is not in libicuda: macuda's "
                     "tensor_unlock.c is unreviewed (docs/import-plan.md). Unset it to boot without it");
}
#endif
