// F10 (docs/audit/C-bringup.md, fuzz plan): sha256.c against CommonCrypto, on arbitrary bytes (differential).
#include "sha256.h"
#include <CommonCrypto/CommonDigest.h>
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  uint8_t a[32], b[32];
  tinynv_sha256(data, size, a);
  CC_SHA256(data, (CC_LONG)size, b);
  FUZZ_CHECK(!(memcmp(a, b, 32)));
  return 0;
}
