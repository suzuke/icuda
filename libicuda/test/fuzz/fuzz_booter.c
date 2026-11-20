// F3 (docs/audit/C-bringup.md, fuzz plan): the booter container parse on arbitrary bytes. Invariants: the payload, the
// code and the data the falcon will be told to load are inside it (L2).
#include "flcn.h"
#include "tinynv_internal.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  uint8_t *copy = malloc(size ? size : 1);
  if (!copy) return 0;
  memcpy(copy, data, size);
  tinynv_booter_t b;
  memset(&b, 0, sizeof b);
  uint8_t *image = NULL;
  size_t len = 0;
  if (!tinynv_flcn_booter_parse(copy, size, "fuzz", &b, &image, &len)) {
    FUZZ_CHECK(!(!image || len > size));
    FUZZ_CHECK(!((uint64_t)b.code_off + b.code_sz > len || (uint64_t)b.data_off + b.data_sz > len));
    volatile uint8_t sink = len ? image[len - 1] : 0;
    (void)sink;
  }
  free(image);
  free(copy);
  return 0;
}
