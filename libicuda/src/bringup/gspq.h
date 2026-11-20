// Written for module C (docs/audit/C-bringup.md H1, L7): the GSP message queues, validated.
//
// Both queues live in one host allocation the GPU also writes, so every field read out of it is the card's word and
// is checked before it is used as a size, a count or an offset. The rules are NVIDIA's own (src/common/shared/msgq/
// msgq.c msgqRxLink and msgqTxGetFreeSpace, src/nvidia/src/kernel/gpu/gsp/message_queue_cpu.c GspMsgQueueReceiveStatus,
// open-gpu-kernel-modules 570.86.16), plus the bounds a host reader needs that the firmware side gets from its own
// allocation:
//   - a queue header: version 0, size == the queue's region, msgSize 4096, msgCount == (size - entryOff) / msgSize,
//     rxHdrOff >= 32 and entryOff >= rxHdrOff + 4 (so both pointers sit in the header page), the region inside the span;
//   - a record: 1 <= elemCount <= 16 and <= the slots written, 80 <= 48 + length <= elemCount * 4096, checksum
//     (_checkSum32 over the record at its natural length, padded to eight) folds to zero, seqNum is the next expected.
//     A record that fails is read again (NVIDIA retries three times: GSP-RM may still be writing it), then refused;
//   - the pointers this side owns (the status queue's read pointer, the command queue's write pointer) are kept here
//     and only ever written out: memory the card can write is never asked what this side's own position is.
// The core is pure: it reaches the allocation only through `io`, every access checked against io->span first, so the
// fuzz harness (test/fuzz/fuzz_gspq.c, F5) runs it over a snapshot with nothing else.
#ifndef TINYNV_GSPQ_H
#define TINYNV_GSPQ_H
#include "nv_structs.h"
#include <stddef.h>
#include <stdint.h>

#define TINYNV_GSPQ_MSG_SIZE 0x1000u                                        // GSP_MSG_QUEUE_ELEMENT_SIZE_MIN
#define TINYNV_GSPQ_MAX_ELEMS 16u                                           // GSP_MSG_QUEUE_ELEMENT_SIZE_MAX / MIN
#define TINYNV_GSPQ_REC_MAX (TINYNV_GSPQ_MAX_ELEMS * TINYNV_GSPQ_MSG_SIZE)   // 64 KB
#define TINYNV_GSPQ_HDRS (sizeof(tinynv_msg_element_t) + sizeof(tinynv_msg_header_t))   // 80
#define TINYNV_GSPQ_RETRIES 3

typedef struct {
  uint64_t base;      // where this queue starts inside the shared allocation
  uint64_t entries;   // where its message slots start
  uint64_t rx_off;    // where the read pointer of this queue lives, or 0 until the other end exists
  tinynv_msgq_tx_header_t tx;   // the header as validated at attach; nothing in it is read again
  uint32_t seq;       // the next sequence number: sent on the command queue, expected on the status queue
  uint32_t ptr;       // this side's own pointer: the write pointer of the command queue, the read pointer of the status
                      // queue. Kept here, written out, never read back
} tinynv_rpcq_t;

typedef struct {
  // 0, or -1 when the transport failed (the caller's transport has the reason). Never called outside [0, span).
  int (*rd)(void *ctx, uint64_t off, void *dst, size_t n);
  int (*wr)(void *ctx, uint64_t off, const void *src, size_t n);
  void *ctx;
  uint64_t span;      // the allocation's length
} tinynv_gspq_io_t;

enum {
  TINYNV_GSPQ_OK = 1,         // a record (recv) / the record is in the ring (send)
  TINYNV_GSPQ_EMPTY = 0,      // recv: nothing to read
  TINYNV_GSPQ_CORRUPT = -1,   // the card's memory breaks a rule above; `why` says which
  TINYNV_GSPQ_IO = -2,        // the transport failed
  TINYNV_GSPQ_FULL = -3,      // send: the peer has not read enough of the ring yet; try again
};

// A record as delivered: the copy out of the ring (no field of it is read from the ring again), and where the rpc's
// own payload is in it. `payload_len` is the rpc length minus its 32 byte header: what a consumer may read.
typedef struct {
  uint8_t buf[TINYNV_GSPQ_REC_MAX];
  uint32_t elems, seq, function, result, payload_len;
  const uint8_t *payload;
} tinynv_gspq_rec_t;

// NVIDIA's _checkSum32: the exclusive-or of the bytes as 64 bit words, folded in half. `n` is rounded up to eight and
// those bytes are read, so the buffer must hold them.
uint32_t tinynv_gspq_checksum(const uint8_t *p, size_t n);

// 0 when `h` describes a queue that fits [base, base + region) of a `span` byte allocation, by the rules above; -1 with
// the reason in `why`.
int tinynv_gspq_check_header(const tinynv_msgq_tx_header_t *h, uint64_t base, uint64_t region, uint64_t span, char *why,
                             size_t n);

// Read the header at `base` once, check it, and fill q (entries, tx; seq and ptr zero). TINYNV_GSPQ_OK, _CORRUPT or _IO.
int tinynv_gspq_attach(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, uint64_t base, uint64_t region, char *why, size_t n);

// Take the next record of the status queue `q` (its read pointer lives at q->rx_off) into `r`, consume it (q->ptr
// advances by its element count and is written to q->rx_off) and expect the next sequence number.
// TINYNV_GSPQ_OK, _EMPTY, _CORRUPT or _IO.
int tinynv_gspq_recv(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, tinynv_gspq_rec_t *r, char *why, size_t n);

// Build the record for `func` with `len` payload bytes into `rec` (TINYNV_GSPQ_REC_MAX bytes) with q->seq, and return
// its element count, or 0 when it does not fit one record.
uint32_t tinynv_gspq_build(const tinynv_rpcq_t *q, uint32_t func, const void *payload, size_t len, uint8_t *rec);

// Put a built record of `elems` elements at the command queue's write pointer, publish the new write pointer and
// advance q->seq. The peer's read pointer (at q->rx_off, when it is not 0) bounds the free space; with no peer yet
// nothing has been read, so the ring holds msgCount - 1 elements. TINYNV_GSPQ_OK, _FULL, _CORRUPT or _IO.
int tinynv_gspq_send(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, const uint8_t *rec, uint32_t elems, char *why,
                     size_t n);

#endif
