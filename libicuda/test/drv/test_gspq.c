// Written for module C (docs/audit/C-bringup.md H1, L7)
#include "gpu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define QSZ 0x40000ull
#define PT 0x2000ull
#define CMD PT
#define STAT (PT + QSZ)
#define END (PT + 2 * QSZ)
#define SPAN (END + (1ull << 20))
#define SLOTS 63u
#define MSG 0x1000u
#define STAT_RP (CMD + 32)
#define CMD_RP (STAT + 32)

static uint8_t mem[SPAN];
static int overrun, stat_written, ring_written;
static uint64_t first_overrun;

static uint64_t flip_at;
static uint32_t flip_val;
static int flip_after, flip_reads;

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
static void m9_control_ok(void) {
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
static void m9_short_reply(void) {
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
static void m9_promote_0x57(void) {
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0x57) == 0, "m9_promote_0x57: 0x57 on PROMOTE_CTX failed the boot");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0x1f) == 1, "m9_promote_0x57: 0x1f on PROMOTE_CTX passed");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_GET_GSP_RM_FREE_HEAP, 0x57) == 1, "m9_promote_0x57: 0x57 passed on another fatal control");
  CHECK(tinynv_gsp_control_status_fatal(TINYNV_CTRL_CMD_GPU_PROMOTE_CTX, 0) == 0, "m9_promote_0x57: status 0 failed");
}
static void m9_control_status(void) {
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
static void m9_root_status(void) {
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
  for (int i = 0; i < 6; i++) g.dev.cfg_bars[i] = 0xdead0000u + (uint32_t)i * 0x10;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(vd != 0 && vd != 0xffffffffu, "restore_fails: the null device answers config space (%#x)", vd);
  CHECK(rc != 0 && strstr(tinynv_last_error(), "could not be put back"), "restore_fails: a restore that did not take "
        "passed (rc %d): %s", rc, rc ? tinynv_last_error() : "");
  done();
}


static void ok_wrapped(void) {
  if (setup()) return;
  uint32_t seq = 0;
  for (uint32_t s = 0; s < 60; s++) put_rec(STAT, s, 1, seq++, 0x1234, "filler", 6, 0, 0);
  put_rec(STAT, 60, 1, seq++, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  header(STAT, 61);
  int rc = tinynv_gsp_init_hw(&g);
  CHECK(rc == 0, "ok_wrapped: sixty fillers and the notice: %s", rc ? tinynv_last_error() : "");
  CHECK(get32(STAT_RP) == 61, "ok_wrapped: read pointer 61 after them (%u)", get32(STAT_RP));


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


static void bad_length(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, 77, NULL, 0, 0x100000, 0);
  corrupt_case("bad_length", "status queue");
}


static void bad_elems(void) {
  if (setup()) return;
  header(STAT, 20);
  put_rec(STAT, 0, 17, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_elems", "status queue");
}


static void bad_checksum(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 1);
  corrupt_case("bad_checksum", "checksum");
}


static void bad_seq(void) {
  if (setup()) return;
  header(STAT, 1);
  put_rec(STAT, 0, 1, 5, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_seq", "sequence");
}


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

static void bad_rxhdr(void) {
  if (setup()) return;
  header(STAT, 1);
  put32(STAT + offsetof(tinynv_msgq_tx_header_t, rxHdrOff), 0x7ffffff0u);
  put_rec(STAT, 0, 1, 0, TINYNV_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 0, 0);
  corrupt_case("bad_rxhdr", "status queue");
}

static void bad_wp(void) {
  if (setup()) return;
  header(STAT, 200);
  corrupt_case("bad_wp", "status queue");
}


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


static void send_bad_wp(void) {
  if (up()) return;
  put32(CMD + offsetof(tinynv_msgq_tx_header_t, writePtr), 100);
  (void)tinynv_gsp_unload(&g);
  CHECK(!stat_written && !overrun, "send_bad_wp: nothing written outside the command ring (%d into gsp-rm's half, %d "
        "past the end)", stat_written, overrun);
  done();
}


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
  {
    uint32_t ops[] = {0, R, 0x11, 3, 1000, 2, R, 0x11, 0x11, 0, 0, 4, R, 2};
    seq_case("seq_ok", ops, sizeof ops / 4, 1, NULL);
  }
  {
    uint32_t ops[] = {0, 0xfffffff0u, 1};
    seq_case("seq_bad_reg", ops, sizeof ops / 4, 0, "BAR0");
  }
  {
    uint32_t ops[] = {3, 5000000};
    seq_case("seq_long_delay", ops, sizeof ops / 4, 0, "delay");
  }
  {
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
