


// Both queues live in one host allocation the GPU also writes, so every field read out of it is the card's word and
// is checked before it is used as a size, a count or an offset. The rules are NVIDIA's own (src/common/shared/msgq/
// msgq.c msgqRxLink and msgqTxGetFreeSpace, src/nvidia/src/kernel/gpu/gsp/message_queue_cpu.c GspMsgQueueReceiveStatus,
// open-gpu-kernel-modules 570.86.16), plus the bounds a host reader needs that the firmware side gets from its own
// allocation:
#ifndef TINYNV_GSPQ_H
#define TINYNV_GSPQ_H
#include "nv_structs.h"
#include <stddef.h>
#include <stdint.h>

#define TINYNV_GSPQ_MSG_SIZE 0x1000u
#define TINYNV_GSPQ_MAX_ELEMS 16u
#define TINYNV_GSPQ_REC_MAX (TINYNV_GSPQ_MAX_ELEMS * TINYNV_GSPQ_MSG_SIZE)
#define TINYNV_GSPQ_HDRS (sizeof(tinynv_msg_element_t) + sizeof(tinynv_msg_header_t))
#define TINYNV_GSPQ_RETRIES 3

typedef struct {
  uint64_t base;
  uint64_t entries;
  uint64_t rx_off;
  tinynv_msgq_tx_header_t tx;
  uint32_t seq;
  uint32_t ptr;

} tinynv_rpcq_t;

typedef struct {

  int (*rd)(void *ctx, uint64_t off, void *dst, size_t n);
  int (*wr)(void *ctx, uint64_t off, const void *src, size_t n);
  void *ctx;
  uint64_t span;
} tinynv_gspq_io_t;

enum {
  TINYNV_GSPQ_OK = 1,
  TINYNV_GSPQ_EMPTY = 0,
  TINYNV_GSPQ_CORRUPT = -1,
  TINYNV_GSPQ_IO = -2,
  TINYNV_GSPQ_FULL = -3,
};


typedef struct {
  uint8_t buf[TINYNV_GSPQ_REC_MAX];
  uint32_t elems, seq, function, result, payload_len;
  const uint8_t *payload;
} tinynv_gspq_rec_t;


uint32_t tinynv_gspq_checksum(const uint8_t *p, size_t n);


int tinynv_gspq_check_header(const tinynv_msgq_tx_header_t *h, uint64_t base, uint64_t region, uint64_t span, char *why,
                             size_t n);


int tinynv_gspq_attach(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, uint64_t base, uint64_t region, char *why, size_t n);


int tinynv_gspq_recv(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, tinynv_gspq_rec_t *r, char *why, size_t n);


uint32_t tinynv_gspq_build(const tinynv_rpcq_t *q, uint32_t func, const void *payload, size_t len, uint8_t *rec);


int tinynv_gspq_send(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, const uint8_t *rec, uint32_t elems, char *why,
                     size_t n);

#endif
