// Written for module C (docs/audit/C-bringup.md H1, L7): the GSP message queues, validated. gspq.h has the rules and
// where each comes from.
#include "gspq.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MSG TINYNV_GSPQ_MSG_SIZE

static void say(char *why, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void say(char *why, size_t n, const char *fmt, ...) {
  if (!why || !n) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(why, n, fmt, ap);
  va_end(ap);
}

// every access is checked against the span here, before the transport sees it: the offsets below are derived from
// validated fields, so a refusal here is this file's own bug, and it is reported as corruption rather than made
static int io_rd(const tinynv_gspq_io_t *io, uint64_t off, void *dst, size_t n, char *why, size_t wn) {
  if (off > io->span || n > io->span - off) {
    say(why, wn, "a queue read at %#llx+%#zx is outside the %#llx byte allocation", (unsigned long long)off, n,
        (unsigned long long)io->span);
    return TINYNV_GSPQ_CORRUPT;
  }
  return io->rd(io->ctx, off, dst, n) ? TINYNV_GSPQ_IO : TINYNV_GSPQ_OK;
}
static int io_wr(const tinynv_gspq_io_t *io, uint64_t off, const void *src, size_t n, char *why, size_t wn) {
  if (off > io->span || n > io->span - off) {
    say(why, wn, "a queue write at %#llx+%#zx is outside the %#llx byte allocation", (unsigned long long)off, n,
        (unsigned long long)io->span);
    return TINYNV_GSPQ_CORRUPT;
  }
  return io->wr(io->ctx, off, src, n) ? TINYNV_GSPQ_IO : TINYNV_GSPQ_OK;
}

uint32_t tinynv_gspq_checksum(const uint8_t *p, size_t n) {
  uint64_t sum = 0;
  for (size_t i = 0; i < n; i += 8) {
    uint64_t w;
    memcpy(&w, p + i, 8);
    sum ^= w;
  }
  return (uint32_t)(sum >> 32) ^ (uint32_t)sum;
}

int tinynv_gspq_check_header(const tinynv_msgq_tx_header_t *h, uint64_t base, uint64_t region, uint64_t span, char *why,
                             size_t n) {
  if (base > span || region > span - base) {
    say(why, n, "queue at %#llx+%#llx is outside the %#llx byte allocation", (unsigned long long)base,
        (unsigned long long)region, (unsigned long long)span);
    return -1;
  }
  if (h->version != 0) { say(why, n, "header version %u, not 0", h->version); return -1; }
  if (h->size != region) { say(why, n, "header size %#x, not the queue's %#llx", h->size, (unsigned long long)region); return -1; }
  if (h->msgSize != MSG) { say(why, n, "header slot size %#x, not %#x", h->msgSize, MSG); return -1; }
  if (h->size < MSG || h->entryOff > h->size - MSG) {
    say(why, n, "header entry offset %#x leaves no slot in %#x bytes", h->entryOff, h->size);
    return -1;
  }
  if (h->rxHdrOff < sizeof(tinynv_msgq_tx_header_t) || (uint64_t)h->rxHdrOff + 4 > h->entryOff) {
    say(why, n, "header read-pointer offset %#x is not inside the header (entries at %#x)", h->rxHdrOff, h->entryOff);
    return -1;
  }
  if (h->msgCount != (h->size - h->entryOff) / MSG) {
    say(why, n, "header slot count %u, not the %u that fit", h->msgCount, (h->size - h->entryOff) / MSG);
    return -1;
  }
  return 0;
}

int tinynv_gspq_attach(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, uint64_t base, uint64_t region, char *why, size_t n) {
  tinynv_msgq_tx_header_t h;
  int rc = io_rd(io, base, &h, sizeof h, why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  if (tinynv_gspq_check_header(&h, base, region, io->span, why, n)) return TINYNV_GSPQ_CORRUPT;
  memset(q, 0, sizeof *q);
  q->base = base;
  q->entries = base + h.entryOff;
  q->tx = h;
  return TINYNV_GSPQ_OK;
}

// One look at the record at the read pointer: copy it out of the ring element by element (a record may wrap), then
// check the copy. TINYNV_GSPQ_OK, _EMPTY, _IO, or _CORRUPT with the reason, which the caller may retry.
static int recv_once(const tinynv_gspq_io_t *io, const tinynv_rpcq_t *q, tinynv_gspq_rec_t *r, char *why, size_t n) {
  const uint32_t count = q->tx.msgCount, rp = q->ptr;
  uint32_t wp;
  int rc = io_rd(io, q->base + offsetof(tinynv_msgq_tx_header_t, writePtr), &wp, sizeof wp, why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  if (wp >= count) { say(why, n, "write pointer %u is outside its %u slots", wp, count); return TINYNV_GSPQ_CORRUPT; }
  if (wp == rp) return TINYNV_GSPQ_EMPTY;
  const uint32_t avail = wp > rp ? wp - rp : wp + (count - rp);

  rc = io_rd(io, q->entries + (uint64_t)rp * MSG, r->buf, MSG, why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  tinynv_msg_element_t e;
  memcpy(&e, r->buf, sizeof e);
  if (e.elemCount < 1 || e.elemCount > TINYNV_GSPQ_MAX_ELEMS || e.elemCount > avail) {
    say(why, n, "record at slot %u says %u elements (%u written, at most %u)", rp, e.elemCount, avail,
        TINYNV_GSPQ_MAX_ELEMS);
    return TINYNV_GSPQ_CORRUPT;
  }
  for (uint32_t i = 1; i < e.elemCount; i++) {
    uint32_t slot = rp + i < count ? rp + i : rp + i - count;
    rc = io_rd(io, q->entries + (uint64_t)slot * MSG, r->buf + (size_t)i * MSG, MSG, why, n);
    if (rc != TINYNV_GSPQ_OK) return rc;
  }
  tinynv_msg_header_t h;
  memcpy(&h, r->buf + sizeof e, sizeof h);
  const uint64_t len = sizeof e + (uint64_t)h.length;
  if (len < TINYNV_GSPQ_HDRS || len > (uint64_t)e.elemCount * MSG) {
    say(why, n, "record at slot %u is %llu bytes in %u elements", rp, (unsigned long long)len, e.elemCount);
    return TINYNV_GSPQ_CORRUPT;
  }
  // the sender's own rule: the checksum covers the record at its natural length, padded to eight bytes, with the
  // checksum field in it, so a record that arrived whole folds to zero. len <= elemCount * 4096, a multiple of eight.
  uint32_t sum = tinynv_gspq_checksum(r->buf, (size_t)((len + 7) & ~7ull));
  if (sum) { say(why, n, "record at slot %u fails its checksum (%#x)", rp, sum); return TINYNV_GSPQ_CORRUPT; }
  if (e.seqNum != q->seq) {
    say(why, n, "record at slot %u has sequence number %u, expected %u", rp, e.seqNum, q->seq);
    return TINYNV_GSPQ_CORRUPT;
  }
  r->elems = e.elemCount;
  r->seq = e.seqNum;
  r->function = h.function;
  r->result = h.rpc_result;
  r->payload = r->buf + TINYNV_GSPQ_HDRS;
  r->payload_len = (uint32_t)(len - TINYNV_GSPQ_HDRS);
  return TINYNV_GSPQ_OK;
}

int tinynv_gspq_recv(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, tinynv_gspq_rec_t *r, char *why, size_t n) {
  if (!q->tx.msgCount || q->ptr >= q->tx.msgCount || !q->rx_off) {
    say(why, n, "the queue was not attached (read pointer %u of %u slots)", q->ptr, q->tx.msgCount);
    return TINYNV_GSPQ_CORRUPT;
  }
  int rc = TINYNV_GSPQ_CORRUPT;
  // NVIDIA reads a record that fails again, up to three times in all: the sender may still be writing it
  for (int attempt = 0; attempt < TINYNV_GSPQ_RETRIES && rc == TINYNV_GSPQ_CORRUPT; attempt++)
    rc = recv_once(io, q, r, why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  q->ptr = q->ptr + r->elems < q->tx.msgCount ? q->ptr + r->elems : q->ptr + r->elems - q->tx.msgCount;
  q->seq++;
  return io_wr(io, q->rx_off, &q->ptr, sizeof q->ptr, why, n);
}

uint32_t tinynv_gspq_build(const tinynv_rpcq_t *q, uint32_t func, const void *payload, size_t len, uint8_t *rec) {
  if (len > TINYNV_GSPQ_REC_MAX - TINYNV_GSPQ_HDRS) return 0;
  const size_t total = TINYNV_GSPQ_HDRS + len;
  const uint32_t elems = (uint32_t)((total + MSG - 1) / MSG);
  memset(rec, 0, (size_t)elems * MSG);
  tinynv_msg_header_t mh;
  memset(&mh, 0, sizeof mh);
  mh.header_version = TINYNV_MSG_HEADER_VERSION;
  mh.signature = TINYNV_MSG_SIGNATURE_VALID;
  mh.rpc_result = mh.rpc_result_private = TINYNV_MSG_RESULT_PENDING;
  mh.function = func;
  mh.length = (uint32_t)(sizeof mh + len);
  memcpy(rec + sizeof(tinynv_msg_element_t), &mh, sizeof mh);
  if (len) memcpy(rec + TINYNV_GSPQ_HDRS, payload, len);
  tinynv_msg_element_t e;
  memset(&e, 0, sizeof e);
  e.elemCount = elems;
  e.seqNum = q->seq;
  memcpy(rec, &e, sizeof e);
  // with the checksum field zero, over the natural length padded to eight (the tail is zero: memset above)
  e.checkSum = tinynv_gspq_checksum(rec, (total + 7) & ~(size_t)7);
  memcpy(rec, &e, sizeof e);
  return elems;
}

int tinynv_gspq_send(const tinynv_gspq_io_t *io, tinynv_rpcq_t *q, const uint8_t *rec, uint32_t elems, char *why,
                     size_t n) {
  const uint32_t count = q->tx.msgCount, wp = q->ptr;
  if (!count || wp >= count || !elems || elems > TINYNV_GSPQ_MAX_ELEMS) {
    say(why, n, "the queue was not attached or the record is malformed (write pointer %u of %u slots, %u elements)", wp,
        count, elems);
    return TINYNV_GSPQ_CORRUPT;
  }
  if (elems > count - 1) {
    say(why, n, "a %u element record does not fit a ring of %u slots", elems, count);
    return TINYNV_GSPQ_CORRUPT;
  }
  uint32_t rp = 0;   // before the peer exists, nothing has been read: the ring starts at slot 0
  if (q->rx_off) {
    int rc = io_rd(io, q->rx_off, &rp, sizeof rp, why, n);
    if (rc != TINYNV_GSPQ_OK) return rc;
    if (rp >= count) { say(why, n, "the peer's read pointer %u is outside its %u slots", rp, count); return TINYNV_GSPQ_CORRUPT; }
  }
  // msgqTxGetFreeSpace: one slot always stays empty, so a full ring and an empty one differ
  uint32_t free = rp + (count - 1 - wp);
  if (free >= count) free -= count;
  if (elems > free) return TINYNV_GSPQ_FULL;

  const uint64_t ring_len = (uint64_t)count * MSG, off = (uint64_t)wp * MSG, total = (uint64_t)elems * MSG;
  const uint64_t first = total < ring_len - off ? total : ring_len - off;
  int rc = io_wr(io, q->entries + off, rec, (size_t)first, why, n);
  if (rc == TINYNV_GSPQ_OK && first < total) rc = io_wr(io, q->entries, rec + first, (size_t)(total - first), why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  __sync_synchronize();   // the record before the pointer that publishes it
  uint32_t next = wp + elems < count ? wp + elems : wp + elems - count;
  rc = io_wr(io, q->base + offsetof(tinynv_msgq_tx_header_t, writePtr), &next, sizeof next, why, n);
  if (rc != TINYNV_GSPQ_OK) return rc;
  q->ptr = next;
  q->seq++;
  return TINYNV_GSPQ_OK;
}
