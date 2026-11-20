// F5 (docs/audit/C-bringup.md, fuzz plan): the GSP message queues (bringup/gspq.c) over a snapshot of queue memory.
//
// Input: flags, the start read pointer, gsp-rm's read pointer of our queue, a send length, then the status queue's
// bytes. flags bit 0 writes a valid header (keeping the input's write pointer) so records are reached; bit 1 sets the
// expected sequence number to the one at the read pointer; bit 2 makes the "card" change a byte of the queue after
// every read (a writer racing the reader: everything must hold on the reader's private copy).
// Invariants: no access outside the allocation (the callbacks abort); a delivered record has 1..16 elements and a
// payload that fits them; the read pointer advanced by exactly the element count and was written out; at most
// msgCount - 1 records per drain from a still snapshot; a send writes only inside the command ring, and only when the
// peer's read pointer leaves room.
#include "gspq.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define QSZ 0x10000u               // a 15-slot queue: small enough that records wrap often
#define SPAN (2 * QSZ)
static uint8_t mem[SPAN];
static uint32_t race, race_seed;
static uint64_t ring_lo, ring_hi;   // where a send may write: the command ring, and its write pointer

static int rd(void *ctx, uint64_t off, void *dst, size_t n) {
  (void)ctx;
  FUZZ_CHECK(!(off > SPAN || n > SPAN - off));
  memcpy(dst, mem + off, n);
  if (race) {   // the card writes somewhere in the status queue after every read
    race_seed = race_seed * 1103515245u + 12345u;
    mem[QSZ + (race_seed >> 8) % QSZ] ^= (uint8_t)(race_seed >> 24);
  }
  return 0;
}
static int wr(void *ctx, uint64_t off, const void *src, size_t n) {
  (void)ctx;
  FUZZ_CHECK(!(off > SPAN || n > SPAN - off));
  int ours = (off >= ring_lo && off + n <= ring_hi) || (off == 16 && n == 4) || (off == 32 && n == 4);
  FUZZ_CHECK(!(!ours));   // a write anywhere but the command ring, its write pointer, or our status read pointer
  memcpy(mem + off, src, n);
  return 0;
}

static void header(uint8_t *at, uint32_t wp) {
  tinynv_msgq_tx_header_t h = {.version = 0, .size = QSZ, .msgSize = 0x1000, .msgCount = (QSZ - 0x1000) / 0x1000,
                               .writePtr = wp, .flags = 1, .rxHdrOff = 32, .entryOff = 0x1000};
  memcpy(at, &h, sizeof h);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 5) return 0;
  uint8_t flags = data[0], rp0 = data[1], peer = data[2];
  uint16_t send_len;
  memcpy(&send_len, data + 3, 2);
  memset(mem, 0, sizeof mem);
  size_t n = size - 5 < QSZ ? size - 5 : QSZ;
  memcpy(mem + QSZ, data + 5, n);
  if (flags & 1) {
    uint32_t wp;
    memcpy(&wp, mem + QSZ + 16, 4);
    header(mem + QSZ, wp);
  }
  header(mem, 0);
  race = 0;
  ring_lo = 0x1000;
  ring_hi = QSZ;
  tinynv_gspq_io_t io = {.rd = rd, .wr = wr, .ctx = NULL, .span = SPAN};
  static tinynv_gspq_rec_t r;
  char why[192];

  // the status queue
  tinynv_rpcq_t s;
  if (tinynv_gspq_attach(&io, &s, QSZ, QSZ, why, sizeof why) == TINYNV_GSPQ_OK) {
    FUZZ_CHECK(!(s.entries < QSZ + 32 || s.entries + (uint64_t)s.tx.msgCount * 0x1000 > SPAN));
    s.rx_off = 32;
    s.ptr = rp0 % s.tx.msgCount;
    if (flags & 2) memcpy(&s.seq, mem + s.entries + (uint64_t)s.ptr * 0x1000 + 36, 4);
    race = flags & 4;
    race_seed = (uint32_t)size * 2654435761u;
    uint32_t got = 0;
    for (uint32_t i = 0; i <= s.tx.msgCount + 1; i++) {
      uint32_t before = s.ptr;
      int rc = tinynv_gspq_recv(&io, &s, &r, why, sizeof why);
      if (rc != TINYNV_GSPQ_OK) break;
      got++;
      FUZZ_CHECK(!(r.elems < 1 || r.elems > TINYNV_GSPQ_MAX_ELEMS));
      FUZZ_CHECK(!((uint64_t)r.payload_len + TINYNV_GSPQ_HDRS > (uint64_t)r.elems * 0x1000));
      FUZZ_CHECK(!(s.ptr != (before + r.elems) % s.tx.msgCount));
      uint32_t out;
      memcpy(&out, mem + 32, 4);
      FUZZ_CHECK(!(out != s.ptr));
      volatile uint8_t sink = r.payload_len ? r.payload[r.payload_len - 1] : 0;
      (void)sink;
    }
    FUZZ_CHECK(!(!race && got > s.tx.msgCount - 1));
    race = 0;
  }

  // the command queue: one send of send_len bytes, with gsp-rm's read pointer at `peer`
  tinynv_rpcq_t c;
  header(mem, 0);
  FUZZ_CHECK(!(tinynv_gspq_attach(&io, &c, 0, QSZ, why, sizeof why) != TINYNV_GSPQ_OK));
  c.ptr = (flags >> 3) % c.tx.msgCount;
  c.rx_off = QSZ + 32;
  uint32_t peer_rp = peer % (c.tx.msgCount + 2);   // sometimes outside the ring
  memcpy(mem + QSZ + 32, &peer_rp, 4);
  static uint8_t rec[TINYNV_GSPQ_REC_MAX], payload[TINYNV_GSPQ_REC_MAX];
  uint32_t elems = tinynv_gspq_build(&c, 77, payload, send_len, rec);
  if (send_len <= TINYNV_GSPQ_REC_MAX - TINYNV_GSPQ_HDRS) {
    FUZZ_CHECK(!(!elems || elems > TINYNV_GSPQ_MAX_ELEMS));
    FUZZ_CHECK(!(tinynv_gspq_checksum(rec, ((size_t)TINYNV_GSPQ_HDRS + send_len + 7) & ~(size_t)7)));   // folds to zero
    uint32_t before = c.ptr;
    int rc = tinynv_gspq_send(&io, &c, rec, elems, why, sizeof why);
    uint32_t free_ = (peer_rp + c.tx.msgCount - before - 1) % c.tx.msgCount;
    FUZZ_CHECK(!(rc == TINYNV_GSPQ_OK && (peer_rp >= c.tx.msgCount || elems > free_)));
    FUZZ_CHECK(!(rc == TINYNV_GSPQ_FULL && peer_rp < c.tx.msgCount && elems <= free_ && elems < c.tx.msgCount));
    FUZZ_CHECK(!(rc == TINYNV_GSPQ_OK && c.ptr != (before + elems) % c.tx.msgCount));
  } else FUZZ_CHECK(!(elems));
  return 0;
}
