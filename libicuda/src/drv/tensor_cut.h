#ifndef TINYNV_TENSOR_CUT_H
#define TINYNV_TENSOR_CUT_H
// Written for the port (phase 1b skeleton)
#include "tinynv_internal.h"
#include <stdlib.h>
#include <string.h>

static inline int tinynv_tensor_unlock_cut(void) {
  const char *e = getenv("TINYNV_TENSOR_UNLOCK");
  if (!e || !*e || !strcmp(e, "0")) return 0;
  return tinynv_fail("TINYNV_TENSOR_UNLOCK=%s is set, but this build does not include the optional tensor unlock module: "
                     "to use it, rebuild with make TENSOR_UNLOCK=1 (GPL-2.0-only, see NOTICE). Unset it to boot without it",
                     e);
}
#endif
