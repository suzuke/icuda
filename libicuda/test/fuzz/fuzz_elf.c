// F2 (docs/audit/C-bringup.md, fuzz plan): the firmware ELF reader on arbitrary bytes. The first byte picks the section
// name; the rest is the file. Invariant: a section that is found lies inside the blob.
#include "fw.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const char *names[] = {".fwimage", ".fwsignature_ga10x", "image", "hash", "signature", "publickey"};
  if (!size) return 0;
  const char *name = names[data[0] % 6];
  // a private copy, so the blob is exactly the input and ASan sees one byte past it
  uint8_t *copy = malloc(size - 1 ? size - 1 : 1);
  if (!copy) return 0;
  memcpy(copy, data + 1, size - 1);
  tinynv_blob_t b = {copy, size - 1};
  const uint8_t *out = NULL;
  size_t n = 0;
  if (!tinynv_elf_section(&b, name, &out, &n)) {
    FUZZ_CHECK(!(out < copy || out > copy + b.size || n > (size_t)(copy + b.size - out)));
    volatile uint8_t sink = 0;
    for (size_t i = 0; i < n; i += 4096) sink ^= out[i];   // touch it: ASan checks the claim
    if (n) sink ^= out[n - 1];
    (void)sink;
  }
  free(copy);
  return 0;
}
