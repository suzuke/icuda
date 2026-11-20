// Written for module D (D-M1, the allocator half): a request whose size arithmetic overflows is refused, never turned into
// a small block. tlsf_alloc adds the alignment to the size and rounds the sum up to its bucket; both wrapped for a request
// near 2^64, and the audit's probe got the whole 1 GiB heap back for 2^64 - 4096. Each refusal must also leave the
// allocator as it was: nothing handed out, and a request that fits still served afterwards.
//
// PRE-REGISTERED (before the fix): the four near-2^64 requests are served (or crash on the negative shift under UBSan);
// the controls pass on both builds.
#include "tlsf.h"
#include <stdio.h>
#include <stdint.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void) {
  tinynv_tlsf_t *a = tinynv_tlsf_new(1ull << 30, 0x4200000);
  CHECK(a != NULL, "new");
  if (!a) return 1;
  static const struct { uint64_t size, align; } bad[] = {
    {UINT64_MAX - 4095, 1}, {UINT64_MAX, 1}, {1ull << 63, 4096}, {16, UINT64_MAX}, {16, 1ull << 63},
    {(1ull << 30) + 1, 1}, {UINT64_MAX - (1ull << 20), 1ull << 21},
  };
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    tinynv_tlsf_free_all(a);   // each on a fresh heap, so one served request does not hide the next
    a = tinynv_tlsf_new(1ull << 30, 0x4200000);
    if (!a) return 1;
    uint64_t r = tinynv_tlsf_alloc(a, bad[i].size, bad[i].align);
    CHECK(r == TINYNV_TLSF_FAIL, "request %#llx aligned %#llx was served at %#llx (%llu bytes now handed out)",
          (unsigned long long)bad[i].size, (unsigned long long)bad[i].align, (unsigned long long)r,
          (unsigned long long)tinynv_tlsf_used(a));
    CHECK(tinynv_tlsf_used(a) == 0, "after request %zu: %llu bytes handed out", i, (unsigned long long)tinynv_tlsf_used(a));
  }
  // controls: half the heap, aligned, is there to be had, and given back
  tinynv_tlsf_free_all(a);
  a = tinynv_tlsf_new(1ull << 30, 0x4200000);
  if (!a) return 1;
  uint64_t r = tinynv_tlsf_alloc(a, 1ull << 29, 4096);
  CHECK(r != TINYNV_TLSF_FAIL && tinynv_tlsf_used(a) == 1ull << 29, "half the heap was refused");
  CHECK(r == TINYNV_TLSF_FAIL || tinynv_tlsf_release(a, r) == 0, "release");
  r = tinynv_tlsf_alloc(a, 12345, 1u << 20);
  CHECK(r != TINYNV_TLSF_FAIL && r % (1u << 20) == 0, "an ordinary aligned request was refused");
  tinynv_tlsf_free_all(a);
  printf(fails ? "%d of %d checks failed\n" : "tlsf bounds: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
