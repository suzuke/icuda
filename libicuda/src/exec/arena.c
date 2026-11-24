// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/arena.c.


#include "exec.h"


static uint64_t seg_of(const tinynv_exec_region_t *rg, uint64_t off) {
  return off * TINYNV_EXEC_SEGMENTS / rg->size;
}

uint64_t tinynv_arena_place(const tinynv_exec_region_t *rg, uint64_t bytes, uint64_t align, int *wrap) {
  uint64_t off = (rg->next + align - 1) & ~(align - 1);
  *wrap = off + bytes > rg->size;
  return off;
}


uint64_t tinynv_arena_wait_for(const tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) {
  if (!bytes || !rg->size || off + bytes > rg->size) return 0;
  uint64_t want = 0;
  for (uint64_t i = seg_of(rg, off); i <= seg_of(rg, off + bytes - 1); i++)
    if (rg->seg_value[i] > want) want = rg->seg_value[i];
  return want;
}


static void widen(uint64_t *lo, uint64_t *hi, uint64_t a, uint64_t b) {
  if (*hi == *lo) { *lo = a; *hi = b; return; }
  if (a < *lo) *lo = a;
  if (b > *hi) *hi = b;
}


uint64_t tinynv_arena_enter(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) {
  if (!bytes || !rg->size || off + bytes > rg->size) return 0;
  uint64_t s0 = seg_of(rg, off), s1 = seg_of(rg, off + bytes - 1), want = 0;
  if (s0 < rg->seg_entered) s0 = rg->seg_entered;
  for (uint64_t i = s0; i <= s1; i++) {
    if (rg->seg_value[i] > want) want = rg->seg_value[i];
    rg->seg_value[i] = 0;
  }
  if (s1 + 1 > rg->seg_entered) rg->seg_entered = s1 + 1;
  return want;
}

void tinynv_arena_take(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) {
  rg->next = off + bytes;
  widen(&rg->dirty_lo, &rg->dirty_hi, off, off + bytes);
  widen(&rg->used_lo, &rg->used_hi, off, off + bytes);
}


void tinynv_arena_mark(tinynv_exec_region_t *rg, uint64_t lo, uint64_t hi, uint64_t value) {
  if (hi <= lo || !rg->size || hi > rg->size) return;
  for (uint64_t i = seg_of(rg, lo); i <= seg_of(rg, hi - 1); i++)
    if (value > rg->seg_value[i]) rg->seg_value[i] = value;
}

void tinynv_arena_submitted(tinynv_exec_region_t *rg, uint64_t value) {
  tinynv_arena_mark(rg, rg->used_lo, rg->used_hi, value);
  rg->used_lo = rg->used_hi = 0;
}


int tinynv_arena_rewind(tinynv_exec_region_t *rg) {
  int held = rg->dirty_hi == rg->dirty_lo && rg->used_hi == rg->used_lo;
  rg->next = 0;
  rg->seg_entered = 0;
  rg->dirty_lo = rg->dirty_hi = 0;
  rg->used_lo = rg->used_hi = 0;
  return held ? 0 : -1;
}
