// F6 (docs/audit/C-bringup.md, fuzz plan): GSP-RM's register sequences (bringup/gspseq.c) on a fake device with a
// virtual clock. Input: one byte choosing which device operation fails (0 = none), then the request (40-byte header and
// the operations). Invariants: every register touched is 4-byte aligned inside BAR0; the run ends within its budget
// plus one bounded step; no read past the message (ASan, on a heap copy of exactly its length).
#include "gspseq.h"
#include "tinynv_internal.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BAR0 (16u << 20)
#define BUDGET 10.0
static double clock_s;
static unsigned calls, fail_at;
static uint32_t regs[64];

static int touch(uint32_t off) {
  FUZZ_CHECK(!((off & 3) || (uint64_t)off + 4 > BAR0));
  return ++calls == fail_at ? -1 : 0;
}
static int rd(void *ctx, uint32_t off, uint32_t *v) { (void)ctx; *v = regs[(off >> 2) % 64]; return touch(off); }
static int wr(void *ctx, uint32_t off, uint32_t v) { (void)ctx; regs[(off >> 2) % 64] = v; return touch(off); }
static int poll(void *ctx, uint32_t off, uint32_t mask, uint32_t val, double timeout_s) {
  (void)ctx;
  if (touch(off)) return -1;
  FUZZ_CHECK(!(timeout_s < 0 || timeout_s > 10.0));
  if ((regs[(off >> 2) % 64] & mask) == val) return 0;
  clock_s += timeout_s;   // a poll that never matches costs its whole timeout
  return -1;
}
static void sleep_us(void *ctx, uint32_t us) {
  (void)ctx;
  FUZZ_CHECK(!(us > TINYNV_SEQ_DELAY_MAX_US));
  clock_s += us / 1e6;
}
static double now(void *ctx) { (void)ctx; return clock_s; }
static int falcon(void *ctx, uint32_t op) {
  (void)ctx;
  FUZZ_CHECK(!(op < 5 || op > 8));
  clock_s += 0.001;
  return ++calls == fail_at ? -1 : 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (!size) return 0;
  fail_at = data[0];
  calls = 0;
  clock_s = 1000.0;
  memset(regs, 0, sizeof regs);
  uint8_t *msg = malloc(size - 1 ? size - 1 : 1);
  if (!msg) return 0;
  memcpy(msg, data + 1, size - 1);
  tinynv_seq_io_t io = {.ctx = NULL, .bar0_size = BAR0, .rd = rd, .wr = wr, .poll = poll, .sleep_us = sleep_us,
                        .now = now, .falcon = falcon};
  uint32_t saved[TINYNV_SEQ_SAVE_SLOTS];
  unsigned nops = 0;
  (void)tinynv_gsp_seq_run(&io, msg, size - 1, BUDGET, saved, &nops);
  // the budget is checked before each operation, and no single operation costs more than a delay (0.1 s), a falcon
  // step (here 1 ms) or a poll bounded by what was left
  FUZZ_CHECK(!(clock_s - 1000.0 > BUDGET + 0.1 + 1e-6));
  free(msg);
  return 0;
}
