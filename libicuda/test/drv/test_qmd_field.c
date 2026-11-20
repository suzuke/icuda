// Written for module D (found by fuzz_qmd): tinynv_qmd_set and _get gather a field's bytes into one 64-bit word, so a
// field may span at most 64 bits counting its offset in its first byte, and must lie inside the descriptor. Neither was
// checked: a field of 64 bits not starting on a byte, or one wider, shifted a 64-bit value by 64 (undefined; UBSan
// reports qmd.c:92), and get read past the block for a field beyond it. Today only the constant tables reach either.
//
// PRE-REGISTERED (before the fix): set accepts [4,67] and [0,64], get reads past the block (3 checks fail; the UB itself
// under UBSan), and a v3 get reads the bytes past its shorter block (1 more);
// the in-range controls pass on both builds.
#include "qmd.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void) {
  tinynv_qmd_t q;
  memset(&q, 0, sizeof q);
  CHECK(!tinynv_qmd_set(&q, 0, 63, 0x0123456789abcdefull) && tinynv_qmd_get(&q, 0, 63) == 0x0123456789abcdefull, "control: [0,63]");
  CHECK(!tinynv_qmd_set(&q, 68, 123, 0xabcdefull) && tinynv_qmd_get(&q, 68, 123) == 0xabcdefull, "control: [68,123] (56 bits at 4)");
  memset(&q, 0, sizeof q);
  CHECK(tinynv_qmd_set(&q, 4, 67, 1) == -1, "a 64 bit field at bit 4 (nine bytes) was accepted");
  CHECK(tinynv_qmd_set(&q, 0, 64, 1) == -1, "a 65 bit field was accepted");
  CHECK(tinynv_qmd_get(&q, 8 * TINYNV_QMD_BYTES, 8 * TINYNV_QMD_BYTES + 7) == 0, "a field past the block read something");
  CHECK(tinynv_qmd_set(&q, 8 * TINYNV_QMD_BYTES, 8 * TINYNV_QMD_BYTES + 7, 1) == -1, "a field past the block was set");
  // the newer generation's block is shorter (TINYNV_QMD_V3_BYTES): get answers for the block set writes, not the array
  memset(&q, 0, sizeof q);
  q.v3 = 1;
  CHECK(!tinynv_qmd_set(&q, 8 * TINYNV_QMD_V3_BYTES - 8, 8 * TINYNV_QMD_V3_BYTES - 1, 0xa5) &&
        tinynv_qmd_get(&q, 8 * TINYNV_QMD_V3_BYTES - 8, 8 * TINYNV_QMD_V3_BYTES - 1) == 0xa5, "v3 control: the last byte");
  CHECK(tinynv_qmd_set(&q, 8 * TINYNV_QMD_V3_BYTES, 8 * TINYNV_QMD_V3_BYTES + 7, 1) == -1, "v3: a field past the block was set");
  q.b[TINYNV_QMD_V3_BYTES] = 0x5a;   // bytes past a v3 block are not part of it
  CHECK(tinynv_qmd_get(&q, 8 * TINYNV_QMD_V3_BYTES, 8 * TINYNV_QMD_V3_BYTES + 7) == 0, "v3: get read past the block");
  printf(fails ? "%d of %d checks failed\n" : "qmd fields: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
