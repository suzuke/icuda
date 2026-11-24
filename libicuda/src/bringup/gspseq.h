// Written for module C (docs/audit/C-bringup.md M6, M7, F6)
#ifndef TINYNV_GSPSEQ_H
#define TINYNV_GSPSEQ_H
#include <stddef.h>
#include <stdint.h>

#define TINYNV_SEQ_HDR 40
#define TINYNV_SEQ_DELAY_MAX_US 100000u
#define TINYNV_SEQ_SAVE_SLOTS 8

typedef struct {
  void *ctx;
  uint64_t bar0_size;
  int (*rd)(void *ctx, uint32_t off, uint32_t *v);
  int (*wr)(void *ctx, uint32_t off, uint32_t v);

  int (*poll)(void *ctx, uint32_t off, uint32_t mask, uint32_t val, double timeout_s);
  void (*sleep_us)(void *ctx, uint32_t us);
  double (*now)(void *ctx);
  int (*falcon)(void *ctx, uint32_t op);
} tinynv_seq_io_t;


int tinynv_gsp_seq_run(const tinynv_seq_io_t *io, const uint8_t *msg, size_t len, double budget_s,
                       uint32_t saved[TINYNV_SEQ_SAVE_SLOTS], unsigned *nops);
#endif
