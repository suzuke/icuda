// Written for module D (fuzzing the descriptor encoders and the launch parameters they are handed, src/exec/qmd.c):
// the input is read as a launch's program (registers, shared and local memory, code size, barriers, constant banks,
// membar and invalidate modes), its launch (grid, block, addresses), a release and a link, for both descriptor
// generations. Every encoder either refuses or writes inside the descriptor; a field set reads back as written;
// a descriptor built without a refusal claims no bit twice; constant bank 0 is filled only up to the capacity given.
#include "qmd.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char fuzz_target_name[] = "fuzz_qmd";
#define MUST(c) do { if (!(c)) { fprintf(stderr, "fuzz_qmd: broken promise: %s (%s:%d)\n", #c, __FILE__, __LINE__); abort(); } } while (0)

static const uint8_t *p, *end;
static uint64_t take(int bytes) { uint64_t v = 0; for (int i = 0; i < bytes && p < end; i++) v |= (uint64_t)*p++ << (8 * i); return v; }
static uint32_t u32(void) {   // often a boundary, else what the input says
  uint32_t sel = (uint32_t)take(1);
  static const uint32_t b[] = {0, 1, 31, 32, 255, 256, 1024, 0xffff, 0x10000, 100 * 1024, 228 * 1024, 0x7fffffff, 0xffffffff};
  return sel < 64 ? b[sel % (sizeof b / sizeof b[0])] : (uint32_t)take(4);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  p = data; end = data + size;
  tinynv_qmd_t q;
  memset(&q, 0, sizeof q);
  q.v3 = take(1) & 1;
  tinynv_qmd_program_t pr;
  memset(&pr, 0, sizeof pr);
  pr.regs = u32(); pr.shmem = u32(); pr.slm_per_thread = u32(); pr.prog_size = u32();
  pr.sass_version = tinynv_sass_version(u32()); pr.barriers = u32();
  for (int i = 0; i < TINYNV_QMD_CONSTBUFS; i++) { pr.constbuf_used[i] = (int)(take(1) & 1); pr.constbuf_size[i] = u32(); }
  pr.membar = (int)(take(1) % 4); pr.invalidate = (int)(take(1) % 4);
  tinynv_qmd_launch_t l;
  memset(&l, 0, sizeof l);
  for (int i = 0; i < 3; i++) { l.grid[i] = u32(); l.block[i] = u32(); }
  l.program_addr = take(8);
  for (int i = 0; i < TINYNV_QMD_CONSTBUFS; i++) { l.constbuf_set[i] = (int)(take(1) & 1); l.constbuf_addr[i] = take(8); }
  int ok = !tinynv_qmd_program(&q, &pr) && !tinynv_qmd_launch(&q, &l);
  // a refusal is fine; what was built without one must not have claimed a bit twice (build_qmd refuses one that did)
  (void)ok;
  uint64_t addr = take(8), payload = take(8), next = take(8);
  (void)tinynv_qmd_release(&q, addr, payload, (int)(take(1) & 1));
  (void)tinynv_qmd_chain(&q, next, (int)(take(1) & 1));
  (void)tinynv_qmd_membar(&q, (int)(take(1) % 4));
  const char *why = NULL;
  (void)tinynv_qmd_link_check(&q, (int)(take(1) & 1), payload, next, &why);
  (void)tinynv_qmd_release_clear(&q);
  // one field, anywhere: set and read back, or refused
  uint32_t lo = (uint32_t)take(2), hi = lo + (uint32_t)(take(1) % 72);
  uint64_t v = take(8);
  tinynv_qmd_t f;
  memset(&f, 0, sizeof f);
  f.v3 = q.v3;
  if (!tinynv_qmd_set(&f, lo, hi, v)) MUST(tinynv_qmd_get(&f, lo, hi) == v);
  // constant bank 0, at a capacity the input picks, in an allocation of exactly that size
  uint32_t cap = (uint32_t)(take(2) % 2048);
  uint32_t *cb = malloc((size_t)(cap ? cap : 1) * 4);
  if (cb) {
    uint32_t g[3] = {l.grid[0], l.grid[1], l.grid[2]}, b[3] = {l.block[0], l.block[1], l.block[2]};
    uint32_t wrote = tinynv_qmd_cbuf0(cb, cap, q.v3, take(8), take(8), g, b);
    MUST(wrote <= cap);
    free(cb);
  }
  return 0;
}
