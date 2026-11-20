// Written for module C (docs/audit/C-bringup.md M6, M7, F6): GSP-RM's register sequences, bounded.
//
// GSP-RM can ask the driver to run a short program on its behalf: register writes, read-modify-writes, polls, delays,
// a register save, and four falcon steps. The program arrives in a status-queue record, so it is the card's word like
// everything else there, and it is now checked before each operation runs:
//   - a register offset must be 4-byte aligned and inside BAR0 (the old sequencer wrote any 32-bit offset);
//   - a delay is at most 100 ms (NVIDIA's own sequences ask for microseconds; the old one slept up to 4294 s per op);
//   - the whole sequence has a time budget, which the caller takes from its own deadline, and a poll waits at most what
//     is left of it (the old one waited 10 s per poll, as many polls as the record held);
//   - a read that failed is not written back under a mask (M7: it used to write all ones), and a failure ends the run.
// The core reaches the device only through `io`, so the fuzz harness (test/fuzz/fuzz_seq.c) runs it against a fake
// device with a virtual clock.
#ifndef TINYNV_GSPSEQ_H
#define TINYNV_GSPSEQ_H
#include <stddef.h>
#include <stdint.h>

#define TINYNV_SEQ_HDR 40              // rpc_run_cpu_sequencer_v17_00: bufferSizeDWord, cmdIndex, regSaveArea[8]
#define TINYNV_SEQ_DELAY_MAX_US 100000u
#define TINYNV_SEQ_SAVE_SLOTS 8

typedef struct {
  void *ctx;
  uint64_t bar0_size;
  int (*rd)(void *ctx, uint32_t off, uint32_t *v);   // 0, or -1 with the reason recorded (tinynv_last_error)
  int (*wr)(void *ctx, uint32_t off, uint32_t v);    // likewise
  // 0 once (reg & mask) == val, -1 when it did not within timeout_s (or the transport failed)
  int (*poll)(void *ctx, uint32_t off, uint32_t mask, uint32_t val, double timeout_s);
  void (*sleep_us)(void *ctx, uint32_t us);
  double (*now)(void *ctx);
  int (*falcon)(void *ctx, uint32_t op);             // ops 5 to 8; 0 or -1
} tinynv_seq_io_t;

// Run the sequence in `msg` (`len` bytes, header included) within `budget_s` seconds. `saved` takes op 4's saves.
// 0, or -1 with the reason in tinynv_last_error; *nops is how many operations started.
int tinynv_gsp_seq_run(const tinynv_seq_io_t *io, const uint8_t *msg, size_t len, double budget_s,
                       uint32_t saved[TINYNV_SEQ_SAVE_SLOTS], unsigned *nops);
#endif
