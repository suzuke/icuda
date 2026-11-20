// Written for module D (fuzzing F7, F8 and the descriptor encoders): the deterministic driver `make fuzz-d` gates on.
// Any fuzz_*.c target links against it (or against libFuzzer instead, which brings its own main). It runs every seed
// as given, then N mutants: a seed picked in turn, copied into an allocation of exactly its length (so a read one past
// the end is AddressSanitizer's to see), and changed by 1-8 of: a bit flip, a byte set to a boundary value, a 16/32/64
// bit field overwritten with a boundary value, a run of bytes deleted, inserted or duplicated, a splice from another
// seed. The PRNG is seeded from the target's name and the count, so a failing run repeats exactly: rerun it with
// FUZZ_SAVE_EVERY=1 and the mutant that failed is left in fuzz-crash.bin (written before each run).
//   usage: fuzz_<target> N [seed files...]   (no seed files: one empty input and one of 64 zero bytes)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
extern const char fuzz_target_name[];

static uint64_t s;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static const uint64_t edge[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x10000, 0x7fffffff, 0x80000000,
                                0xffffffff, 0x100000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull, 0x40, 0x1000,
                                0xfffffff0, 0xfffffffffffffff0ull};
#define NEDGE (sizeof edge / sizeof edge[0])

typedef struct { uint8_t *b; size_t n; } buf_t;

static void mutate(buf_t *m, const buf_t *seeds, int nseeds, size_t cap) {
  int k = 1 + (int)(rnd() % 8);
  for (int i = 0; i < k; i++) {
    size_t n = m->n;
    switch (rnd() % 7) {
      case 0: if (n) m->b[rnd() % n] ^= (uint8_t)(1u << (rnd() % 8)); break;
      case 1: if (n) m->b[rnd() % n] = (uint8_t)edge[rnd() % NEDGE]; break;
      case 2: {   // a field, at an aligned offset as ELF and descriptor fields are
        int w = 2 << (rnd() % 3);
        if (n >= (size_t)w) { size_t at = (rnd() % (n - (size_t)w + 1)) & ~(size_t)(w - 1); uint64_t v = edge[rnd() % NEDGE]; memcpy(m->b + at, &v, (size_t)w); }
        break;
      }
      case 3: if (n > 1) { size_t at = rnd() % n, len = 1 + rnd() % (n - at < 64 ? n - at : 64); memmove(m->b + at, m->b + at + len, n - at - len); m->n -= len; } break;
      case 4: if (n + 64 <= cap) { size_t at = n ? rnd() % n : 0, len = 1 + rnd() % 64; memmove(m->b + at + len, m->b + at, n - at); for (size_t j = 0; j < len; j++) m->b[at + j] = (uint8_t)rnd(); m->n += len; } break;
      case 5: if (n > 8 && n + 64 <= cap) { size_t from = rnd() % (n - 8), len = 1 + rnd() % 64; if (from + len > n) len = n - from; size_t at = rnd() % n; memmove(m->b + at + len, m->b + at, n - at); memmove(m->b + at, m->b + from + (from >= at ? len : 0), len); m->n += len; } break;
      case 6: { const buf_t *o = &seeds[rnd() % (unsigned)nseeds]; if (o->n && n) { size_t from = rnd() % o->n, len = 1 + rnd() % 256, at = rnd() % n; if (from + len > o->n) len = o->n - from; if (at + len > n) len = n - at; memcpy(m->b + at, o->b + from, len); } break; }
    }
  }
}

static int run(const uint8_t *b, size_t n) {
  uint8_t *exact = malloc(n ? n : 1);
  if (!exact) return -1;
  memcpy(exact, b, n);
  LLVMFuzzerTestOneInput(exact, n);
  free(exact);
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s N [seeds...]\n", argv[0]); return 2; }
  long N = strtol(argv[1], NULL, 0);
  int nseeds = argc > 2 ? argc - 2 : 2;
  buf_t *seeds = calloc((size_t)nseeds, sizeof *seeds);
  size_t cap = 64;
  if (argc > 2) {
    for (int i = 0; i < nseeds; i++) {
      FILE *f = fopen(argv[2 + i], "rb");
      if (!f) { perror(argv[2 + i]); return 2; }
      fseek(f, 0, SEEK_END);
      long len = ftell(f);
      fseek(f, 0, SEEK_SET);
      seeds[i].b = malloc((size_t)len + 1);
      seeds[i].n = fread(seeds[i].b, 1, (size_t)len, f);
      fclose(f);
      if (seeds[i].n + 4096 > cap) cap = seeds[i].n + 4096;
    }
  } else {
    seeds[0].b = calloc(1, 1); seeds[0].n = 0;
    seeds[1].b = calloc(1, 64); seeds[1].n = 64;
    cap = 4096;
  }
  s = 0x9e3779b97f4a7c15ull ^ (uint64_t)N;
  for (const char *p = fuzz_target_name; *p; p++) s = (s ^ (uint8_t)*p) * 0x100000001b3ull;
  if (!s) s = 1;
  for (int i = 0; i < nseeds; i++) run(seeds[i].b, seeds[i].n);
  buf_t m = {malloc(cap), 0};
  if (!m.b) { fprintf(stderr, "%s: out of memory for the mutant buffer\n", fuzz_target_name); return 2; }
  for (long it = 0; it < N; it++) {
    const buf_t *from = &seeds[it % nseeds];
    memcpy(m.b, from->b, from->n);
    m.n = from->n;
    mutate(&m, seeds, nseeds, cap);
    if (getenv("FUZZ_SAVE_EVERY")) {
      FILE *f = fopen("fuzz-crash.bin", "wb");
      if (f) { fwrite(m.b, 1, m.n, f); fclose(f); }
    }
    run(m.b, m.n);
  }
  remove("fuzz-crash.bin");
  free(m.b);
  for (int i = 0; i < nseeds; i++) free(seeds[i].b);
  free(seeds);
  printf("%s: %d seeds and %ld mutants, no failure\n", fuzz_target_name, nseeds, N);
  return 0;
}
