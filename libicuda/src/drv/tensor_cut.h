// Written for the port (phase 1b skeleton): where the fp8 path was cut.
//
// macuda's "tensor unlock" (cuda-shim/libtinynv/src/tensor_unlock.c, tensor_unlock.h, tensor_unlock_state.h; the
// TINYNV_TENSOR_UNLOCK knob, GA10x full-rate fp8/tensor overrides through a SEC2 transaction) is NOT in libicuda: its
// audit was not completed and docs/import-plan.md keeps it out until it is reviewed by a human or rewritten ("Must be
// settled before any public release", 3). The cut sites, by their macuda 4dfe821 lines:
//   flcn.c:396        tinynv_tensor_unlock(g) after FWSEC: removed. The knob is refused before the device is touched:
//                     at the top of tinynv_gpu_open (exec/gpu.c) and of tinynv.c's device_boot, which runs first.
//                     (Refusing at the old site would be after FWSEC had run and placed WPR2, and the chain-of-trust
//                     boot, flcn.c:446, never reached it at all.)
//   gpu.c:46, :163    tinynv_tensor_cleanup(g): removed (nothing is ever pending)
//   gpu.c:74-87       the cold-reset retry for a pending tensor transaction: removed
//   gpu.h:26-31       the `tensor` state in tinynv_gpu_t: removed
// With the knob unset, empty or "0" the boot is what macuda's was with it off. Any other value fails the open with the
// reason, before any device op, rather than silently running without what was asked for.
#ifndef TINYNV_TENSOR_CUT_H
#define TINYNV_TENSOR_CUT_H
#include "tinynv_internal.h"
#include <stdlib.h>
#include <string.h>

static inline int tinynv_tensor_unlock_cut(void) {
  const char *e = getenv("TINYNV_TENSOR_UNLOCK");
  if (!e || !*e || !strcmp(e, "0")) return 0;
  return tinynv_fail("TINYNV_TENSOR_UNLOCK=%s is set, but the tensor unlock (fp8) path is not in libicuda: macuda's "
                     "tensor_unlock.c is unreviewed (docs/import-plan.md). Unset it to boot without it", e);
}
#endif
