// F4 (docs/audit/C-bringup.md, fuzz plan): the riscv bootloader container's header check on arbitrary bytes.
// Invariants: the payload is inside the file and within the reservation's bound.
#include "gsp.h"
#include "fw_layout.h"
#include "tinynv_internal.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  uint8_t *copy = malloc(size ? size : 1);
  if (!copy) return 0;
  memcpy(copy, data, size);
  tinynv_riscv_ucode_desc_t desc;
  const uint8_t *payload = NULL;
  size_t n = 0;
  if (!tinynv_gsp_bl_parse(copy, size, &desc, &payload, &n)) {
    FUZZ_CHECK(!(payload < copy || payload > copy + size || n > (size_t)(copy + size - payload) || n > TINYNV_FW_BOOTBIN_BOUND));
    volatile uint8_t sink = n ? payload[n - 1] : 0;
    (void)sink;
  }
  free(copy);
  return 0;
}
