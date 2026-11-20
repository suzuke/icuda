// Written for module D (fuzzing F8): the allocator's size arithmetic (src/exec/tlsf.c). The input is a program of
// operations on a 1 GiB heap at a 2 MiB-aligned base: allocate (a size and an alignment taken from the input, often
// near a power of two or 2^64), release one of the live blocks, release an address never handed out. After every step
// the allocator must still keep its promises: every live block lies inside the heap, aligned as asked (from the base), at least as large
// as asked and overlapping no other; the used count is the sum of the live blocks; a refused release changes nothing.
#include "tlsf.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char fuzz_target_name[] = "fuzz_tlsf";
#define MUST(c) do { if (!(c)) { fprintf(stderr, "fuzz_tlsf: broken promise: %s (%s:%d)\n", #c, __FILE__, __LINE__); abort(); } } while (0)
#define HEAP (1ull << 30)
#define BASE 0x4200000ull
#define LIVE 128

static uint64_t take(const uint8_t **p, const uint8_t *end, int bytes) {
  uint64_t v = 0;
  for (int i = 0; i < bytes && *p < end; i++) v |= (uint64_t)*(*p)++ << (8 * i);
  return v;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  tinynv_tlsf_t *a = tinynv_tlsf_new(HEAP, BASE);
  if (!a) return 0;
  struct { uint64_t at, size, align; } live[LIVE];
  int n = 0;
  const uint8_t *p = data, *end = data + size;
  while (p < end) {
    uint8_t op = *p++;
    if (op % 4 != 3) {   // allocate
      uint64_t sz = take(&p, end, 8), al;
      switch (op >> 4 & 3) { case 0: sz &= 0xfffff; break; case 1: sz &= 0x3fffffff; break; case 2: sz = ~0ull - (sz & 0xffff); break; default: break; }
      al = (op >> 6) ? 1ull << (take(&p, end, 1) % 64) : take(&p, end, 8);
      uint64_t r = tinynv_tlsf_alloc(a, sz, al);
      if (r == TINYNV_TLSF_FAIL) continue;
      uint64_t got = tinynv_tlsf_block_size(a, r);
      MUST(r >= BASE && got >= sz && got <= HEAP && r - BASE <= HEAP - got);
      // aligned within the heap: the allocator rounds the block's offset, and its base is the caller's to align (the
      // oracle's TLSF does the same, and the replayed boot depends on its placements)
      if (al && (al & (al - 1)) == 0) MUST((r - BASE) % al == 0);
      for (int i = 0; i < n; i++) MUST(r + got <= live[i].at || live[i].at + live[i].size <= r);
      if (n < LIVE) { live[n].at = r; live[n].size = got; live[n].align = al; n++; }
      else MUST(tinynv_tlsf_release(a, r) == 0);
    } else if (n && (op & 0x80)) {   // release a live block
      int i = (int)(take(&p, end, 1) % (unsigned)n);
      MUST(tinynv_tlsf_release(a, live[i].at) == 0);
      live[i] = live[--n];
    } else {   // release an address that was never handed out (or one already given back): refused, nothing changes
      uint64_t used = tinynv_tlsf_used(a), at = BASE + (take(&p, end, 4) | 1);
      int is_live = 0;
      for (int i = 0; i < n; i++) is_live |= live[i].at == at;
      if (!is_live) { MUST(tinynv_tlsf_release(a, at) == -1); MUST(tinynv_tlsf_used(a) == used); }
    }
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum += live[i].size;
    MUST(tinynv_tlsf_used(a) == sum);
  }
  tinynv_tlsf_free_all(a);
  return 0;
}
