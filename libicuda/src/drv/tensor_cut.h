


// The cut sites, by their macuda 4dfe821 lines:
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
