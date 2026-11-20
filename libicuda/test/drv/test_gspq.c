// Written for module C (docs/audit/C-bringup.md H1, L7): the GSP message queues, against card-written memory that lies.
//
// Both queues live in one host allocation the GPU writes too, so everything read out of it is the card's word: the
// status queue's header, its write pointer, every record's element header, length and body, and the read pointer GSP-RM
// keeps for our command queue. This runs the driver's own entry points (tinynv_gsp_init_hw, tinynv_gsp_poll,
// tinynv_gsp_unload) over a window that is the allocation plus a megabyte of slack, so an access the driver should never
// make lands somewhere this test can see it instead of being refused by the transport:
//   - any access at or past the allocation's end is an overrun (the old gsp.c:296 read; audit appendix probe_gsp);
//   - any write into the status queue's half is a write into memory only GSP-RM writes;
//   - a write into the command ring while GSP-RM has not read it is an overwrite of an unread command (L7).
// Positive controls first: a one-slot record and a three-slot record wrapped across the ring's end must be delivered
// byte for byte with the read pointer advanced by the record's element count, so a reader that refuses everything does
// not pass. Each case is a fresh null device, because a latch is sticky.
#include "gpu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define QSZ 0x40000ull        // one queue, as init_rm_args sizes it
#define PT 0x2000ull          // where the command queue starts: the queues' own page table sits below it
#define CMD PT
#define STAT (PT + QSZ)
#define END (PT + 2 * QSZ)    // the allocation's end
#define SPAN (END + (1ull << 20))
#define SLOTS 63u
#define MSG 0x1000u
#define STAT_RP (CMD + 32)    // our read pointer of the status queue, in the command queue's header page
#define CMD_RP (STAT + 32)    // gsp-rm's read pointer of the command queue, in the status queue's header page

static uint8_t mem[SPAN];
static int overrun, stat_written, ring_written;
static uint64_t first_overrun;
// the double fetch: reads covering `flip_at` return `flip_val` once `flip_after` reads of it have been answered
static uint64_t flip_at;
static uint32_t flip_val;
static int flip_after, flip_reads;
// a peer that never reads: after this many reads of its read pointer the session is latched, which must end the wait
static int latch_after, peer_reads;
static icd_dev_t *cur;

static void note(uint64_t off, size_t n, int wr) {
  if (off + n > END) { if (!overrun++) first_overrun = off; return; }
  if (wr && off + n > STAT) stat_written++;
  if (wr && off + n > CMD + MSG && off < STAT) ring_written++;
}
static int rec_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  (void)b;
  note(off, n, 0);
  memcpy(dst, mem + off, n);
  if (flip_at && off <= flip_at && flip_at + 4 <= off + n && flip_reads++ >= flip_after)
    memcpy((uint8_t *)dst + (flip_at - off), &flip_val, 4);
  if (latch_after && off <= CMD_RP && CMD_RP + 4 <= off + n && ++peer_reads >= latch_after)
    icd_latch(cur, ICD_ST_LOST, "the test's peer never reads");
  return ICD_OK;
}
static int rec_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  (void)b;
  note(off, n, 1);
  memcpy(mem + off, src, n);
  return ICD_OK;
}
static const struct icd_bar_ops rec_ops = {.rd = rec_rd, .wr = rec_wr};

static void put32(uint64_t off, uint32_t v) { memcpy(mem + off, &v, 4); }
static uint32_t get32(uint64_t off) { uint32_t v; memcpy(&v, mem + off, 4); return v; }

static void header(uint64_t at, uint32_t wp) {
  tinynv_msgq_tx_header_t h = {.version = 0, .size = (uint32_t)QSZ, .msgSize = MSG, .msgCount = SLOTS, .writePtr = wp,
                               .flags = 1, .rxHdrOff = 32, .entryOff = 0x1000};
  memcpy(mem + at, &h, sizeof h);
}

// One record as GSP-RM writes it: element header, rpc header, payload, `elems` slots from `slot`, wrapping per element.
// The checksum is NVIDIA's (_checkSum32 over the record at its natural length, padded to eight); `bad_sum` spoils it.
static uint8_t recbuf[16 * MSG];
static void put_rec(uint64_t q, uint32_t slot, uint32_t elems, uint32_t seq, uint32_t func, const void *payload,
                    uint32_t plen, uint32_t length_override, int bad_sum) {
  memset(recbuf, 0, sizeof recbuf);
  tinynv_msg_element_t e = {.seqNum = seq, .elemCount = elems};
  tinynv_msg_header_t h = {.header_version = TINYNV_MSG_HEADER_VERSION, .signature = 0x43505256, .function = func,
                           .length = length_override ? length_override : (uint32_t)(sizeof h + plen)};
  memcpy(recbuf + sizeof e, &h, sizeof h);
  if (plen) memcpy(recbuf + sizeof e + sizeof h, payload, plen);
  memcpy(recbuf, &e, sizeof e);
  if (!length_override) {
    size_t n = (sizeof e + sizeof h + plen + 7) / 8 * 8;
    uint64_t s = 0;
    for (size_t i = 0; i < n; i += 8) { uint64_t w; memcpy(&w, recbuf + i, 8); s ^= w; }
    e.checkSum = (uint32_t)(s >> 32) ^ (uint32_t)s;
  }
  if (bad_sum) e.checkSum ^= 0x10;
  memcpy(recbuf, &e, sizeof e);
  for (uint32_t i = 0; i < elems && i < 16; i++)
    memcpy(mem + q + 0x1000 + (uint64_t)((slot + i) % SLOTS) * MSG, recbuf + (size_t)i * MSG, MSG);
}

static tinynv_gpu_t g;
static icd_dev_t *d;

// The state tinynv_gsp_init_sw leaves: both queues' memory, our command queue's header written and attached, nothing
// from gsp-rm yet. The status queue's header is the test's to write.
static int setup(void) {
  memset(mem, 0, sizeof mem);
  overrun = stat_written = ring_written = 0;
  flip_at = 0; flip_after = flip_reads = 0;
  latch_after = peer_reads = 0;
  memset(&g, 0, sizeof g);
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK) { CHECK(0, "null device: %s", icd_last_error()); return -1; }
  cur = d;
  g.dev.pci = d;
  if (icd_bar_open(d, 0, 0, 0, &g.dev.mmio) != ICD_OK) { CHECK(0, "BAR0: %s", icd_last_error()); return -1; }
  g.gsp.queues.view = (icd_bar_t){.ptr = NULL, .size = SPAN, .index = -1, .flags = ICD_WIN_HOST, .dev = d, .ops = &rec_ops};
  g.gsp.queue_size = QSZ;
  g.gsp.cmd_q_off = CMD;
  header(CMD, 0);
  g.gsp.cmd_q.base = CMD;
  g.gsp.cmd_q.entries = CMD + 0x1000;
  memcpy(&g.gsp.cmd_q.tx, mem + CMD, sizeof g.gsp.cmd_q.tx);
  return 0;
}
static void done(void) { icd_close(d); d = NULL; }

static int latched(char *why, size_t n) { return icd_state(d, why, n); }

// 1. positive control: one INIT_DONE in one slot
static void ok_one(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(rc == 0, "ok_one: a valid start-up notice is accepted: %s", rc ? tinynv_last_error() : "");
  CHECK(get32(STAT_RP) == 1, "ok_one: the read pointer moved by the record's one element (%u)", get32(STAT_RP));
  CHECK(!overrun && !stat_written, "ok_one: no access outside the allocation (%d) or write to gsp-rm's half (%d)", overrun,
        stat_written);
  done();
}

// M9 (audit C-M9): RPC replies. After a good start-up, gsp-rm's answer to the next call is the test's: slot 1, seq 1.
static int booted(void) {
  if (setup()) return -1;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  if (tinynv_gsp_init_hw(&g)) { CHECK(0, "m9: the start-up: %s", tinynv_last_error()); done(); return -1; }
  return 0;
}
static void answer(uint32_t func, const void *payload, uint32_t len) {
  put_rec(STAT, 1, 1, 1, func, payload, len, 0, 0);
  header(STAT, 2);
}
static void m9_control_ok(void) {   // the control: a full reply's values arrive
  if (booted()) return;
  struct { tinynv_rpc_rm_control_t h; tinynv_gsp_free_heap_t p; } r;
  memset(&r, 0, sizeof r);
  r.h.cmd = TINYNV_CTRL_GET_GSP_RM_FREE_HEAP;
  r.h.paramsSize = sizeof r.p;
  r.p.freeHeapSize = 0x1234000;
  answer(TINYNV_MSG_FUNCTION_GSP_RM_CONTROL, &r, sizeof r);
  uint64_t heap = 0;
  int rc = tinynv_gsp_free_heap(&g, &heap);
  CHECK(rc == 0 && heap == 0x1234000, "m9_control_ok: a full reply (rc %d, heap %#llx): %s", rc, (unsigned long long)heap,
        rc ? tinynv_last_error() : "");
  done();
}
static void m9_short_reply(void) {   // the header alone, no parameters: the caller's zeroed struct must not pass for them
  if (booted()) return;
  tinynv_rpc_rm_control_t h;
  memset(&h, 0, sizeof h);
  h.cmd = TINYNV_CTRL_GET_GSP_RM_FREE_HEAP;
  answer(TINYNV_MSG_FUNCTION_GSP_RM_CONTROL, &h, sizeof h);
  uint64_t heap = 0x77;
  int rc = tinynv_gsp_free_heap(&g, &heap);
  CHECK(rc != 0 && strstr(tinynv_last_error(), "short"), "m9_short_reply: a reply without its parameters was accepted "
        "(rc %d, heap %#llx)", rc, (unsigned long long)heap);
  done();
}
static void m9_promote_0x57(void) {   // the status every working boot gets on GPU_PROMOTE_CTX passes; others do not
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0x57) == 0, "m9_promote_0x57: 0x57 on PROMOTE_CTX failed the boot");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0x1f) == 1, "m9_promote_0x57: 0x1f on PROMOTE_CTX passed");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_GET_GSP_RM_FREE_HEAP, 0x57) == 1, "m9_promote_0x57: 0x57 passed on another fatal control");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0) == 0, "m9_promote_0x57: status 0 failed");
}
static void m9_control_status(void) {   // a full reply carrying RM's refusal of a control whose output is used
  if (booted()) return;
  struct { tinynv_rpc_rm_control_t h; tinynv_gsp_free_heap_t p; } r;
  memset(&r, 0, sizeof r);
  r.h.cmd = TINYNV_CTRL_GET_GSP_RM_FREE_HEAP;
  r.h.status = 0x1f;
  r.h.paramsSize = sizeof r.p;
  answer(TINYNV_MSG_FUNCTION_GSP_RM_CONTROL, &r, sizeof r);
  uint64_t heap = 0;
  int rc = tinynv_gsp_free_heap(&g, &heap);
  CHECK(rc != 0 && strstr(tinynv_last_error(), "status 0x1f"), "m9_control_status: RM's refusal was taken as an answer "
        "(rc %d, heap %#llx)", rc, (unsigned long long)heap);
  done();
}
static void m9_root_status(void) {   // RM refused the root client: nothing after it may run on its handle
  if (booted()) return;
  struct { tinynv_rpc_rm_alloc_t h; tinynv_nv0000_alloc_t p; } r;
  memset(&r, 0, sizeof r);
  r.h.hClass = TINYNV_CLASS_ROOT;
  r.h.status = 0x1f;
  r.h.paramsSize = sizeof r.p;
  answer(TINYNV_MSG_FUNCTION_GSP_RM_ALLOC, &r, sizeof r);
  double t0 = tinynv_now_s();
  int rc = tinynv_gsp_init_objects(&g);
  CHECK(rc != 0 && strstr(tinynv_last_error(), "status 0x1f") && tinynv_now_s() - t0 < 5.0, "m9_root_status: a refused "
        "root client was built on (rc %d after %.1f s): %s", rc, tinynv_now_s() - t0, tinynv_last_error());
  done();
}

// port-status open item (gsp.c:1850 in macuda, now the restore after INIT_DONE in tinynv_gsp_init_hw): a card whose
// windows were cleared and cannot be put back fails the boot, not a line on stderr. A live session (the check runs only
// on one) whose config writes the "transport" refuses, and a snapshot that no longer matches the card.
static int refuse_cfg_wr(icd_dev_t *dd, uint32_t off, uint32_t size, uint32_t v) { (void)dd; (void)off; (void)size; (void)v; return ICD_REFUSED; }
static void restore_fails(void) {
  if (setup()) return;
  static struct icd_dev_ops wrapped;
  wrapped = *d->ops;
  wrapped.cfg_wr = refuse_cfg_wr;
  d->ops = &wrapped;
  d->caps |= ICD_CAP_LIVE;
  uint32_t vd = 0;
  icd_cfg_rd(d, 0, 4, &vd);
  g.dev.cfg_saved = 1;
  g.dev.cfg_cmd = 0x6;
  for (int i = 0; i < 6; i++) g.dev.cfg_bars[i] = 0xdead0000u + (uint32_t)i * 0x10;   // not what the card holds now
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(vd != 0 && vd != 0xffffffffu, "restore_fails: the null device answers config space (%#x)", vd);
  CHECK(rc != 0 && strstr(tinynv_last_error(), "could not be put back"), "restore_fails: a restore that did not take "
        "passed (rc %d): %s", rc, rc ? tinynv_last_error() : "");
  done();
}

// 2. positive control: sixty one-slot records and the notice, then a three-slot register sequence wrapped across the
// ring's end (slots 61, 62, 0). Its last operations live in the wrapped slot; the register they write proves the payload
// arrived whole, and the read pointer must land on 1.
static void ok_wrapped(void) {
  if (setup()) return;
  uint32_t seq = 0;
  for (uint32_t s = 0; s < 60; s++) put_rec(STAT, s, 1, seq++, 0x1234, "filler", 6, 0, 0);
  put_rec(STAT, 60, 1, seq++, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  header(STAT, 61);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(rc == 0, "ok_wrapped: sixty fillers and the notice: %s", rc ? tinynv_last_error() : "");
  CHECK(get32(STAT_RP) == 61, "ok_wrapped: read pointer 61 after them (%u)", get32(STAT_RP));

  // rpc_run_cpu_sequencer: bufferSizeDWord, cmdIndex (words of commands), eight save words, then op 0 (write) triples
  enum { NOPS = 700 };
  static uint32_t w[10 + 3 * NOPS];
  memset(w, 0, sizeof w);
  w[0] = 10 + 3 * NOPS;
  w[1] = 3 * NOPS;
  for (uint32_t i = 0; i < NOPS; i++) {
    w[10 + 3 * i] = 0;
    w[10 + 3 * i + 1] = NV_THERM_I2CS_SCRATCH;
    w[10 + 3 * i + 2] = 0x5eed0000u + i;
  }
  uint32_t plen = (uint32_t)sizeof w, elems = (48 + 32 + plen + MSG - 1) / MSG;
  CHECK(elems == 3, "ok_wrapped: the sequence is three slots (%u)", elems);
  put_rec(STAT, 61, elems, seq++, TINYNV_MSG_EVENT_GSP_RUN_CPU_SEQUENCER, w, plen, 0, 0);
  header(STAT, (61 + elems) % SLOTS);
  int err = tinynv_gsp_poll(&g);
  uint32_t v = 0;
  icd_rd32(&g.dev.mmio, NV_THERM_I2CS_SCRATCH, &v);
  CHECK(err == 0 && g.gsp.cpu_seq_requests == 1, "ok_wrapped: the wrapped sequence ran once (poll %d, %u requests): %s",
        err, g.gsp.cpu_seq_requests, tinynv_last_error());
  CHECK(v == 0x5eed0000u + NOPS - 1, "ok_wrapped: its last operation, in the wrapped slot, arrived intact (%#x)", v);
  CHECK(get32(STAT_RP) == 1, "ok_wrapped: the read pointer advanced by the element count to 1 (%u)", get32(STAT_RP));
  CHECK(!overrun && !stat_written, "ok_wrapped: no access outside the allocation (%d, first %#llx) or write to gsp-rm's "
        "half (%d)", overrun, (unsigned long long)first_overrun, stat_written);
  done();
}

// A corrupt status queue: the boot must fail, without touching memory outside the queue, and the session must be
// latched lost (not MISUSE: the driver made no bad access, the card's memory is garbage).
static void corrupt_case(const char *name, const char *needle) {
  int rc = tinynv_gsp_init_hw(&g);
  char why[256] = "";
  int st = latched(why, sizeof why);
  CHECK(rc != 0, "%s: refused", name);
  CHECK(!overrun, "%s: no access past the allocation (%d, first at %#llx)", name, overrun, (unsigned long long)first_overrun);
  CHECK(!stat_written, "%s: no write into gsp-rm's half (%d)", name, stat_written);
  CHECK(st == ICD_ST_LOST, "%s: the session is latched lost (state %d: %s)", name, st, why);
  CHECK(!needle || strstr(tinynv_last_error(), needle), "%s: the failure says '%s': %s", name, needle ? needle : "",
        tinynv_last_error());
  done();
}

// 3. the audit's probe: a record claiming 1 MB in a 256 KB queue (old gsp.c:296 read past the queue)
static void bad_length(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, 77, NULL, 0, 0x100000, 0);
  corrupt_case("bad_length", "status queue");
}

// 4. a record whose element count is past what NVIDIA allows (16)
static void bad_elems(void) {
  if (setup()) return;
  header(STAT, 20);
  put_rec(STAT, 0, 17, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_elems", "status queue");
}

// 5. a checksum that does not fold to zero
static void bad_checksum(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 1);
  corrupt_case("bad_checksum", "checksum");
}

// 6. a sequence number that is not the next one
static void bad_seq(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 5, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_seq", "sequence");
}

// 7. a record of 4,052 bytes: header and body need two slots, and the element count says so. The old reader advanced by
// ceil(length / slot), one slot, and read the record's second half as a record.
static void two_slot_record(void) {
  if (setup()) return;
  static uint8_t body[4020];
  memset(body, 0xab, sizeof body);
  header(STAT, 2);
  put_rec(STAT, 0, 2, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, body, sizeof body, 0, 0);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(rc == 0, "two_slot_record: accepted: %s", rc ? tinynv_last_error() : "");
  CHECK(get32(STAT_RP) == 2, "two_slot_record: the read pointer advanced by the element count, 2 (%u)", get32(STAT_RP));
  done();
}

// 8. the status queue's header describes slots that do not fit the queue
static void bad_header_count(void) {
  if (setup()) return;
  header(STAT, 1);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, msgCount), 0x10000);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_header_count", "status queue");
}
static void bad_header_size(void) {
  if (setup()) return;
  header(STAT, 1);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, msgSize), 0x100000);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_header_size", "status queue");
}
// 8b. an entry offset that GSP-RM has written and is not 0x1000 (the verifier's gspq_exact v_entry_unaligned). Zero
// means "not written yet" and is waited for; anything else is a header that will never become right. It was waited on
// for 60 s and then refused without latching. Refused at once now, and the session latched like any corrupt queue.
static void bad_entry_off(void) {
  if (setup()) return;
  header(STAT, 1);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, entryOff), 0x1004);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  double t0 = tinynv_now_s();
  corrupt_case("bad_entry_off", "entry offset");
  double took = tinynv_now_s() - t0;
  CHECK(took < 1.0, "bad_entry_off: refused at once, not after the start-up wait (%.1f s)", took);
}
// 9. its read-header offset, which the driver used as an offset into the allocation, points past it
static void bad_rxhdr(void) {
  if (setup()) return;
  header(STAT, 1);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, rxHdrOff), 0x7ffffff0u);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_rxhdr", "status queue");
}
// 10. a status write pointer outside the ring
static void bad_wp(void) {
  if (setup()) return;
  header(STAT, 200);
  corrupt_case("bad_wp", "status queue");
}

// 11. the double fetch: our read pointer reads 0 the first time and 70 after. The old drain compared one read with the
// write pointer and indexed the ring with a second. The driver owns this pointer and must not take it back from memory.
static void double_fetch(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  flip_at = STAT_RP; flip_val = 70; flip_after = 1;
  int rc = tinynv_gsp_init_hw(&g);
  char why[256] = "";
  CHECK(!overrun, "double_fetch: no access past the allocation (%d, first %#llx)", overrun, (unsigned long long)first_overrun);
  CHECK(latched(why, sizeof why) != ICD_ST_MISUSE, "double_fetch: no refused access (%s)", why);
  CHECK(rc == 0, "double_fetch: the record is read where the driver's own pointer says: %s", rc ? tinynv_last_error() : "");
  done();
}

// An up gsp-rm with one notice consumed, for the send cases. The reply to the unload notice is already in the queue
// and the falcon's mailbox already says halted, so a send that goes through finishes at once.
static int up(void) {
  if (setup()) return -1;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  if (tinynv_gsp_init_hw(&g)) { CHECK(0, "up: %s", tinynv_last_error()); done(); return -1; }
  tinynv_unloading_guest_driver_t u = {0};
  put_rec(STAT, 1, 1, 1, TINYNV_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, &u, sizeof u, 0, 0);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, writePtr), 2);
  icd_wr32(&g.dev.mmio, NV_PGSP_FALCON_MAILBOX0, 0x80000000u);
  ring_written = 0;
  return 0;
}

// 12. control: the unload notice goes out into slot 0 and the reply is taken
static void send_ok(void) {
  if (up()) return;
  int rc = tinynv_gsp_unload(&g);
  CHECK(rc == 0, "send_ok: the unload went through: %s", rc ? tinynv_last_error() : "");
  CHECK(get32(CMD + offsetof(tinynv_msgq_tx_header_t, writePtr)) == 1, "send_ok: our write pointer is 1 (%u)",
        get32(CMD + offsetof(tinynv_msgq_tx_header_t, writePtr)));
  CHECK(ring_written && !stat_written && !overrun, "send_ok: written into our ring only (%d, %d, %d)", ring_written,
        stat_written, overrun);
  done();
}

// 13. our command queue's write pointer, in shared memory, reads 100: the old send indexed the ring with it and wrote a
// record into the status queue
static void send_bad_wp(void) {
  if (up()) return;
  put32(CMD + offsetof(tinynv_msgq_tx_header_t, writePtr), 100);
  (void)tinynv_gsp_unload(&g);
  CHECK(!stat_written && !overrun, "send_bad_wp: nothing written outside the command ring (%d into gsp-rm's half, %d "
        "past the end)", stat_written, overrun);
  done();
}

// 14. gsp-rm has read nothing and the ring is full (its read pointer is one past our write pointer): a send waits, and a
// session lost while it waits ends the wait at once. The old send wrote over the unread command.
static void send_full(void) {
  if (up()) return;
  put32(CMD_RP, 1);
  latch_after = 3;
  double t0 = tinynv_now_s();
  int rc = tinynv_gsp_unload(&g);
  double took = tinynv_now_s() - t0;
  CHECK(rc != 0, "send_full: refused");
  CHECK(!ring_written, "send_full: nothing written into a full ring (%d)", ring_written);
  CHECK(took < 2.0, "send_full: the lost session ended the wait (%.2f s)", took);
  done();
}

// 15. gsp-rm's read pointer of our queue is outside the ring
static void send_bad_peer(void) {
  if (up()) return;
  put32(CMD_RP, 1000);
  int rc = tinynv_gsp_unload(&g);
  char why[256] = "";
  CHECK(rc != 0, "send_bad_peer: refused");
  CHECK(!ring_written, "send_bad_peer: nothing written (%d)", ring_written);
  CHECK(latched(why, sizeof why) == ICD_ST_LOST, "send_bad_peer: latched lost (%s)", why);
  done();
}

// --- the register sequencer (audit M6): run with the argument "seq" ---------------------------------------------
// A sequence request then the start-up notice, through tinynv_gsp_init_hw with a 0.5 s start-up wait. The sequence must
// stay inside BAR0 and inside the wait's own deadline.
static uint32_t seqw[64];
static void seq_case(const char *name, const uint32_t *ops, uint32_t nwords, int expect_ok, const char *needle) {
  if (setup()) return;
  memset(seqw, 0, sizeof seqw);
  seqw[0] = 10 + nwords;
  seqw[1] = nwords;
  memcpy(seqw + 10, ops, nwords * 4);
  uint32_t plen = (10 + nwords) * 4;
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_RUN_CPU_SEQUENCER, seqw, plen, 0, 0);
  put_rec(STAT, 1, 1, 1, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  header(STAT, 2);
  double t0 = tinynv_now_s();
  int rc = tinynv_gsp_init_hw(&g);
  double took = tinynv_now_s() - t0;
  char why[256] = "";
  int st = latched(why, sizeof why);
  CHECK(expect_ok ? rc == 0 : rc != 0, "%s: %s (%s)", name, expect_ok ? "accepted" : "refused", rc ? tinynv_last_error() : "");
  CHECK(took < 2.0, "%s: done inside the 0.5 s wait's budget (%.2f s)", name, took);
  CHECK(st != ICD_ST_MISUSE, "%s: no access the transport refused (%s)", name, why);
  CHECK(!needle || strstr(tinynv_last_error(), needle), "%s: says '%s': %s", name, needle ? needle : "", tinynv_last_error());
  done();
}
static void seq_cases(void) {
  setenv("TINYNV_INIT_TIMEOUT", "0.5", 1);
  const uint32_t R = NV_THERM_I2CS_SCRATCH;
  {   // control: a write, a short delay, a poll that matches at once, a save
    uint32_t ops[] = {0, R, 0x11, 3, 1000, 2, R, 0x11, 0x11, 0, 0, 4, R, 2};
    seq_case("seq_ok", ops, sizeof ops / 4, 1, NULL);
  }
  {   // a write far outside BAR0: the old sequencer handed it to the transport, which refused it and latched MISUSE
    uint32_t ops[] = {0, 0xfffffff0u, 1};
    seq_case("seq_bad_reg", ops, sizeof ops / 4, 0, "BAR0");
  }
  {   // a five second delay: the old sequencer slept it
    uint32_t ops[] = {3, 5000000};
    seq_case("seq_long_delay", ops, sizeof ops / 4, 0, "delay");
  }
  {   // three polls that never match: the old sequencer waited ten seconds for each
    uint32_t ops[] = {2, R, 1, 1, 0, 0, 2, R, 1, 1, 0, 0, 2, R, 1, 1, 0, 0};
    seq_case("seq_polls", ops, sizeof ops / 4, 0, NULL);
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "seq")) {
    seq_cases();
    printf(fails ? "gsp sequencer: %d of %d checks failed\n" : "gsp sequencer: all %d checks passed\n", fails ? fails : checks, checks);
    return fails ? 1 : 0;
  }
  setenv("TINYNV_INIT_TIMEOUT", "0.3", 1);
  ok_one();
  m9_control_ok();
  m9_short_reply();
  m9_promote_0x57();
  m9_control_status();
  m9_root_status();
  restore_fails();
  ok_wrapped();
  two_slot_record();
  bad_length();
  bad_elems();
  bad_checksum();
  bad_seq();
  bad_header_count();
  bad_header_size();
  bad_entry_off();
  bad_rxhdr();
  bad_wp();
  double_fetch();
  send_ok();
  send_bad_wp();
  send_full();
  send_bad_peer();
  printf(fails ? "gsp queues: %d of %d checks failed\n" : "gsp queues: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
