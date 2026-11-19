// conntest: the client side of the wire under fault injection (mock_tg's MOCK_TG_FAULT knobs). The tests cover audit
// C1 (its stream-desync part), H1, H2 and H4 and the test gaps beside them (docs/audit/A-B-transport-teardown.md).
// Every case is written once, against a client adapter, and runs on either of two clients:
//   NEW  common/tg_conn.c, the engine (the default);
//   OLD  phase 0's client layer: tg.c's blocking tg_send_all/tg_recv_all, the unbounded tg_resp_tail and tgc.c's
//        rpc. It is shaped like macuda's pci_tinygpu.c rpc() and has no deadline, no reply check and no state.
// `conntest BUILD_DIR --old` runs the OLD client. Each case says what it expects there:
//   RED    it fails on OLD; it is a real test of the fix;
//   GREEN  OLD already gets it right; the case guards the property in the new engine, and says where it was red
//          (macuda);
//   NEW    no old behaviour exists (an API only the engine has); skipped on OLD.
// With --old the run passes only when every RED case fails and every GREEN case passes. That proves the tests bite.
// Each case runs in its own forked child with its own mock, under a watchdog: a hang fails the case instead of the
// run. Nothing here names the real server's socket: TMPDIR is a fresh fake directory and every socket is in /tmp.
//   usage: conntest BUILD_DIR [--old] [CASE...]
#include "../common/tgc.h"
#ifndef CONNTEST_OLD_ONLY
#include "../common/tg_conn.h"
#else
#include "../common/tg_conn.h"   // the API under test (no implementation linked in this build)
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, fails;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static char g_dir[256], g_mock[600], g_icudad[600];
static int g_old;
static int g_via;   // the case talks to icudad, which talks to the mock: libicuda's real path

// ---- the client adapter ----
typedef struct {
  const char *name;
  void *(*wrap)(int fd);
  int (*call)(void *h, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tl, int *fd_out, int ms);
  int (*write)(void *h, uint32_t bar, uint64_t off, const void *src, uint64_t n, int ms);
  int (*read)(void *h, uint32_t bar, uint64_t off, void *dst, uint64_t n, int ms);
  int (*state)(void *h);
  // the engine's own API: NULL on OLD
  int (*progress)(void *h, tg_progress_t *p);
  int (*issue)(void *h, uint32_t bar, uint64_t off, uint32_t len, tg_tok_t *t, int ms);
  int (*take)(void *h, tg_tok_t t, void *dst, uint32_t len, int ms);
  int (*drain)(void *h, const void *pl, uint64_t plen, int ms);
  int (*rescue)(void *h, const tg_req_t *q, tg_resp_t *r, int ms);
  int (*why)(void *h, char *b, size_t n);   // the state and its first cause
  int (*writes)(void *h, uint32_t bar, uint64_t off, const void *src, uint64_t n, uint64_t *sent, int ms);   // write, with bytes sent
} client_t;

// OLD: tgc_rpc / tgc_post over tg_send_all / tg_recv_all, as phase 0's test client and macuda use them
typedef struct { int fd; } old_t;
static void *old_wrap(int fd) { old_t *o = calloc(1, sizeof(*o)); if (o) o->fd = fd; return o; }
static int old_call(void *h, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tl, int *fd_out, int ms) {
  (void)ms;
  size_t n = 0;
  int rc = tgc_rpc(((old_t *)h)->fd, q->cmd, q->bar, q->arg0, q->arg1, q->arg2, NULL, 0, r, tail, cap, &n, fd_out);
  if (tl) *tl = n < cap ? n : cap;   // tgc reports the whole tail; the engine, the bytes stored
  return rc < 0 ? TG_E_DEAD : rc;
}
static int old_write(void *h, uint32_t bar, uint64_t off, const void *src, uint64_t n, int ms) {
  (void)ms;
  return tgc_post(((old_t *)h)->fd, CMD_MMIO_WRITE, bar, off, src, (size_t)n) ? TG_E_DEAD : 0;
}
static int old_read(void *h, uint32_t bar, uint64_t off, void *dst, uint64_t n, int ms) {
  (void)ms;
  tg_resp_t r;
  int rc = tgc_rpc(((old_t *)h)->fd, CMD_MMIO_READ, bar, off, n, 0, NULL, 0, &r, dst, (size_t)n, NULL, NULL);
  return rc < 0 ? TG_E_DEAD : rc;
}
static int old_state(void *h) { (void)h; return TG_CONN_OK; }   // it has none: it never notices anything
static const client_t OLD = {"OLD", old_wrap, old_call, old_write, old_read, old_state, NULL, NULL, NULL, NULL, NULL, NULL, NULL};

#ifndef CONNTEST_OLD_ONLY
static void *new_wrap(int fd) { tg_conn_t *c = malloc(sizeof(*c)); if (c) tg_conn_init(c, fd); return c; }
static int new_call(void *h, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tl, int *fd_out, int ms) {
  return tg_call(h, q, r, tail, cap, tl, fd_out, tg_deadline_ms((uint64_t)ms));
}
static int new_write(void *h, uint32_t bar, uint64_t off, const void *src, uint64_t n, int ms) { return tg_mmio_write(h, bar, off, src, n, NULL, tg_deadline_ms((uint64_t)ms)); }
static int new_writes(void *h, uint32_t bar, uint64_t off, const void *src, uint64_t n, uint64_t *sent, int ms) {
  return tg_mmio_write(h, bar, off, src, n, sent, tg_deadline_ms((uint64_t)ms));
}
static int new_read(void *h, uint32_t bar, uint64_t off, void *dst, uint64_t n, int ms) { return tg_mmio_read(h, bar, off, dst, n, tg_deadline_ms((uint64_t)ms)); }
static int new_state(void *h) { return tg_conn_state(h, NULL, 0); }
static int new_progress(void *h, tg_progress_t *p) { return tg_conn_progress(h, p); }
static int new_issue(void *h, uint32_t bar, uint64_t off, uint32_t len, tg_tok_t *t, int ms) { return tg_read_issue(h, bar, off, len, t, tg_deadline_ms((uint64_t)ms)); }
static int new_take(void *h, tg_tok_t t, void *dst, uint32_t len, int ms) { return tg_read_take(h, t, dst, len, tg_deadline_ms((uint64_t)ms)); }
static int new_drain(void *h, const void *pl, uint64_t plen, int ms) { return tg_conn_drain(h, pl, plen, tg_deadline_ms((uint64_t)ms)); }
static int new_rescue(void *h, const tg_req_t *q, tg_resp_t *r, int ms) { return tg_rescue_call(h, q, r, tg_deadline_ms((uint64_t)ms)); }
static int new_why(void *h, char *b, size_t n) { return tg_conn_state(h, b, n); }
static const client_t NEW = {"NEW", new_wrap, new_call, new_write, new_read, new_state, new_progress, new_issue, new_take, new_drain, new_rescue, new_why, new_writes};
static const char *sname(int s) { return tg_conn_state_name(s); }
#else
static const char *sname(int s) { static char b[16]; snprintf(b, sizeof(b), "%d", s); return b; }
#endif

// ---- per-case harness: one mock, one connection ----
static const client_t *C;
static void *H;
static int g_fd = -1;
static tgc_proc_t g_mp, g_ip;
static char g_sock[400], g_mlog[400], g_isock[400], g_ilog[400];

static uint64_t ms_since(uint64_t t0) { return (tgc_now_ns() - t0) / 1000000ull; }
static int count_lines(const char *log, const char *needle) {
  FILE *f = fopen(log, "r");
  if (!f) return 0;
  char line[1024];
  int n = 0;
  while (fgets(line, sizeof(line), f)) n += strstr(line, needle) != NULL;
  fclose(f);
  return n;
}
static int mock_reqs(void) { usleep(30000); return count_lines(g_mlog, "mock: req "); }
static int mock_has(const char *s) { return tgc_log_has(g_mlog, s); }
static int open_fds(void) { int n = 0; for (int i = 0; i < 4096; i++) n += fcntl(i, F_GETFD) != -1; return n; }
static int cloexec(int fd) { int fl = fcntl(fd, F_GETFD); return fl != -1 && (fl & FD_CLOEXEC); }

// start a mock with the given environment (NAME=VALUE ..., NULL-terminated), connect, and wrap the connection
static int start(const char *const env[]) {
  snprintf(g_sock, sizeof(g_sock), "%s/m%d.sock", g_dir, (int)getpid());
  snprintf(g_mlog, sizeof(g_mlog), "%s/m%d.log", g_dir, (int)getpid());
  setenv("MOCK_TG_TRACE", "1", 1);
  for (int i = 0; env && env[i]; i++) putenv((char *)env[i]);   // this process is the case's own child
  if (tgc_spawn(&g_mp, g_mlog, (char *[]){g_mock, "--listen", g_sock, NULL}) || tgc_wait_path(g_sock, 5000)) {
    CHECK(0, "the mock started");
    return -1;
  }
  if (g_via) {
    snprintf(g_isock, sizeof(g_isock), "%s/i%d.sock", g_dir, (int)getpid());
    snprintf(g_ilog, sizeof(g_ilog), "%s/i%d.log", g_dir, (int)getpid());
    if (tgc_spawn(&g_ip, g_ilog, (char *[]){g_icudad, "--listen", g_isock, "--upstream", g_sock, NULL}) || tgc_wait_path(g_isock, 5000)) {
      CHECK(0, "icudad started");
      return -1;
    }
  }
  g_fd = tgc_connect_wait(g_via ? g_isock : g_sock, 3000);
  CHECK(g_fd >= 0, "connected to the mock");
  if (g_fd < 0) return -1;
  H = C->wrap(g_fd);
  return H ? 0 : -1;
}
static void stop(void) {
  tgc_stop(&g_ip);
  tgc_stop(&g_mp);
  CHECK(!mock_has("SHORT HEADER"), "the mock never read a short request header");
}
static tg_req_t RQ(uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2) {
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = bar, .arg0 = a0, .arg1 = a1, .arg2 = a2};
  return q;
}
static int cfg_read(uint64_t off, uint64_t size, uint64_t *v, int ms) {
  tg_req_t q = RQ(CMD_CFG_READ, 0, off, size, 0);
  tg_resp_t r = {0};
  int rc = C->call(H, &q, &r, NULL, 0, NULL, NULL, ms);
  if (v) *v = r.resp0;
  return rc;
}
static int st(void) { return C->state(H); }
static const char *why(void) {   // the first cause ("" on OLD, which has none)
  static char b[256];
  b[0] = 0;
  if (C->why) C->why(H, b, sizeof(b));
  return b;
}
static int prog(tg_progress_t *p) {
  memset(p, 0, sizeof(*p));
  return C->progress ? C->progress(H, p) : -100;   // OLD: no report at all
}
static void fill(uint8_t *p, size_t n, uint32_t seed) {
  for (size_t i = 0; i < n; i++) { seed = seed * 1664525u + 1013904223u; p[i] = (uint8_t)(seed >> 24); }
}
#define ID 0x250410deu   // the mock's vendor/device id at config offset 0

// ===================== H1: replies out of contract =====================

// an error message over TG_MAX_ERRMSG: no plausible length, so the stream is broken (red in macuda as well, probe
// "longmsg": 255 read, the rest parsed as the next header)
static void c_long_error(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=longerr", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=5000", NULL})) return;
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "the first read is in step");
  int rc = cfg_read(0, 4, &v, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "a 5000-byte error message (over TG_MAX_ERRMSG) latches BROKEN: rc %d, state %s", rc, sname(st()));
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_DEAD, "and the next call is refused");
  CHECK(mock_reqs() == 2, "nothing after it reached the mock (%d requests)", mock_reqs());
  stop();
}
// the audit probe's 300-byte message: plausible, so it is read whole and none of it is taken as the next reply (red
// only in macuda, pci_tinygpu.c:256-258, which read 255 and left the rest). On the first request a message is
// server.c's refusal of the session (server.c:192-196): NEW also latches CLOSED with it, and refuses what follows;
// OLD, with no state, goes on, and its next reply must be in step.
static void c_error_300(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=longerr", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=300", NULL})) return;
  char msg[255];
  size_t tl = 0;
  tg_req_t q = RQ(CMD_CFG_READ, 0, 0, 4, 0);
  tg_resp_t r;
  int rc = C->call(H, &q, &r, msg, sizeof(msg), &tl, NULL, 1000);
  CHECK(rc == 1 && tl == 255 && msg[0] == 'x' && msg[254] == 'x', "a 300-byte error message: status 1, 255 bytes kept (rc %d, %zu)", rc, tl);
  uint64_t v = 0;
  tg_progress_t p;
  if (C->progress)
    CHECK(prog(&p) == 0 && p.recv_have == 0 && st() == TG_CONN_CLOSED && strstr(why(), "refused the session") && cfg_read(0, 4, &v, 1000) == TG_E_DEAD,
          "all of it was read (on a boundary), the session is CLOSED as refused, the next call refused (%s: %s)", sname(st()), why());
  else
    CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "the rest of it was read: the next reply is in step (%#llx)", (unsigned long long)v);
  stop();
}
// resp0 = 2^40 with 64 bytes behind it: no deadline-free client survives that (gap 6/8)
static void c_huge_error(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=hugeerr", "MOCK_TG_FAULT_AT=1", NULL})) return;
  uint64_t t0 = tgc_now_ns();
  int rc = cfg_read(0, 4, NULL, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN && ms_since(t0) < 500, "an error length of 2^40 latches BROKEN at once (rc %d, %s, %llu ms)", rc, sname(st()), (unsigned long long)ms_since(t0));
  stop();
}
static void c_bad_status(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=badstatus", "MOCK_TG_FAULT_AT=1", NULL})) return;
  int rc = cfg_read(0, 4, NULL, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "status 7, which server.c never sends, latches BROKEN (rc %d, %s)", rc, sname(st()));
  stop();
}
// gap 7: status 0 with resp0 != arg1
static void c_mmio_len(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=mmiolen", "MOCK_TG_FAULT_AT=1", NULL})) return;
  uint32_t v = 0;
  tg_req_t q = RQ(CMD_MMIO_READ, 0, 0x100, 4, 0);
  tg_resp_t r;
  size_t tl = 0;
  int rc = C->call(H, &q, &r, &v, sizeof(v), &tl, NULL, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "an MMIO_READ of 4 answered with resp0 8 latches BROKEN (rc %d, %s)", rc, sname(st()));
  uint64_t c = 0;
  rc = cfg_read(0, 4, &c, 1000);
  CHECK(rc == TG_E_DEAD, "the next call is refused, not read from the 4 bytes left over (rc %d, value %#llx)", rc, (unsigned long long)c);
  CHECK(mock_reqs() == 1, "nothing after it reached the mock (%d requests)", mock_reqs());
  stop();
}
static void c_cfg_wide(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=cfgwide", "MOCK_TG_FAULT_AT=1", NULL})) return;
  uint64_t v = 0;
  int rc = cfg_read(4, 2, &v, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_PEER, "a 2-byte CFG_READ answered %#llx latches PEER (rc %d, %s)", (unsigned long long)v, rc, sname(st()));
  stop();
}
// a reply no request asked for (it would be taken as the next call's)
static void c_unsolicited(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=unsolicited", "MOCK_TG_FAULT_AT=1", NULL})) return;
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "the first read is in step");
  usleep(100000);   // the extra reply is on the socket by now
  int rc = cfg_read(0, 4, &v, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "bytes no request asked for latch BROKEN instead of answering the next call (rc %d, value %#llx, %s)", rc, (unsigned long long)v, sname(st()));
  CHECK(mock_reqs() == 1, "and the call was not sent (%d requests)", mock_reqs());
  stop();
}

// ===================== H1 / gap 5 / gap 9: descriptors =====================

static int map_fd(uint64_t size, tg_resp_t *r, int *fd, int ms) {
  tg_req_t q = RQ(CMD_MAP_SYSMEM_FD, 0, size, 0, 0);
  *fd = -1;
  return C->call(H, &q, r, NULL, 0, NULL, fd, ms);
}
static void c_fd_ok(void) {
  if (start(NULL)) return;
  CHECK(cloexec(g_fd), "the connection's socket is close-on-exec");
  tg_resp_t r;
  int fd;
  int rc = map_fd(64 << 10, &r, &fd, 1000);
  CHECK(rc == 0 && fd >= 0 && r.resp0 == 64 << 10, "MAP_SYSMEM_FD 64 KB: one descriptor (rc %d fd %d)", rc, fd);
  if (fd >= 0) {
    CHECK(cloexec(fd), "the received descriptor is close-on-exec");
    uint64_t *m = mmap(NULL, 64 << 10, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && m[0] && m[1] == 64 << 10, "it maps the server's buffer");
    if (m != MAP_FAILED) munmap(m, 64 << 10);
    close(fd);
  }
  stop();
}
// gap 5: the fd reply split across reads (server.c sends it in one sendmsg, a non-conforming peer may not)
static void c_fd_split(void) {
  if (start((const char *[]){"MOCK_TG_SPLIT=1", NULL})) return;
  tg_resp_t r;
  int fd;
  int rc = map_fd(64 << 10, &r, &fd, 2000);
  CHECK(rc == 0 && fd >= 0 && r.resp0 == 64 << 10, "an fd reply in 5 + 12 bytes is read whole, with its descriptor (rc %d fd %d)", rc, fd);
  if (fd >= 0) close(fd);
  uint64_t v = 0;
  rc = cfg_read(0, 4, &v, 2000);
  CHECK(rc == 0 && v == ID, "the next reply is in step (rc %d, %#llx)", rc, (unsigned long long)v);
  stop();
}
static void c_fd_missing(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=nofd", NULL})) return;
  tg_resp_t r;
  int fd, before = open_fds();
  int rc = map_fd(64 << 10, &r, &fd, 1000);
  CHECK(rc == TG_E_DEAD && fd == -1 && st() == TG_CONN_PEER, "status 0 without its descriptor latches PEER, not success without memory (rc %d fd %d %s)", rc, fd, sname(st()));
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.drainable && p.owed == 0, "the stream is still on a boundary: drainable, nothing owed");
  if (fd >= 0) close(fd);
  CHECK(open_fds() == before, "no descriptor left open");
  stop();
}
static void c_fd_extra(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=twofd", NULL})) return;
  tg_resp_t r;
  int fd, before = open_fds();
  int rc = map_fd(64 << 10, &r, &fd, 1000);
  CHECK(rc == TG_E_DEAD && fd == -1 && st() == TG_CONN_PEER, "two descriptors latch PEER (rc %d fd %d %s)", rc, fd, sname(st()));
  if (fd >= 0) close(fd);
  CHECK(open_fds() == before, "both were closed: %d open before, %d after", before, open_fds());
  stop();
}
static void c_fd_on_error(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=fderr", NULL})) return;
  tg_resp_t r;
  int fd, before = open_fds();
  int rc = map_fd(64 << 10, &r, &fd, 1000);
  CHECK(rc == TG_E_DEAD && fd == -1 && st() == TG_CONN_PEER, "a descriptor on an error reply latches PEER (rc %d fd %d %s)", rc, fd, sname(st()));
  CHECK(open_fds() == before, "and it was closed, not handed out with the error: %d open before, %d after", before, open_fds());
  stop();
}
static void c_fd_on_cfg(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=fdcfg", NULL})) return;
  int before = open_fds();
  int rc = cfg_read(0, 4, NULL, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_PEER, "a descriptor on a CFG_READ reply latches PEER (rc %d %s)", rc, sname(st()));
  CHECK(open_fds() == before, "and it was closed");
  stop();
}
static void c_dma_size(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=dmasize", NULL})) return;
  tg_resp_t r;
  int fd, before = open_fds();
  int rc = map_fd(64 << 10, &r, &fd, 1000);
  CHECK(rc == TG_E_DEAD && fd == -1 && st() == TG_CONN_PEER, "a DMA buffer 4 KB short of the size asked for latches PEER (rc %d resp0 %#llx %s)", rc, (unsigned long long)r.resp0, sname(st()));
  if (fd >= 0) close(fd);
  CHECK(open_fds() == before, "its descriptor was closed");
  stop();
}

// ===================== H1: reads split, short, interrupted =====================

static void c_split(void) {
  if (start((const char *[]){"MOCK_TG_SPLIT=1", "MOCK_TG_FAULT=split", "MOCK_TG_FAULT_AT=2", NULL})) return;
  static uint8_t a[4096], b[4096];
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 2000) == 0 && v == ID, "a header in 5 + 12 bytes, 2 ms apart");
  tg_req_t q = RQ(CMD_MMIO_READ, 1, 0x1000, sizeof(a), 0);
  tg_resp_t r;
  size_t tl = 0;
  CHECK(C->call(H, &q, &r, a, sizeof(a), &tl, NULL, 3000) == 0 && tl == sizeof(a), "a 4 KB read: header split 20 ms apart, tail in thirds");
  CHECK(C->read(H, 1, 0x1000, b, sizeof(b), 3000) == 0 && !memcmp(a, b, sizeof(a)), "read again, the same bytes");
  CHECK(cfg_read(0, 4, &v, 2000) == 0 && v == ID && st() == TG_CONN_OK, "and in step after");
  stop();
}
// gap 6: the reply stops after 5 header bytes
static void c_short(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=short", "MOCK_TG_FAULT_AT=1", NULL})) return;
  uint64_t t0 = tgc_now_ns();
  int rc = cfg_read(0, 4, NULL, 300);
  uint64_t el = ms_since(t0);
  CHECK(rc == TG_E_DEAD && el >= 250 && el < 1500, "a reply cut after 5 bytes: the call returns at its deadline (rc %d, %llu ms)", rc, (unsigned long long)el);
  CHECK(st() == TG_CONN_DESYNC, "DESYNC: a reply partly received (%s)", sname(st()));
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.owed == 1 && p.recv_have == 5 && p.recv_left == TG_TAIL_UNKNOWN && p.drainable && !p.send_partial,
        "progress: 1 owed, 5 bytes in hand, the rest unknown, still drainable (owed %u have %llu)", p.owed, (unsigned long long)p.recv_have);
  CHECK(fcntl(g_fd, F_GETFD) != -1, "the engine did not close the fd");
  stop();
}
// gap 4/5: SIGUSR1 without SA_RESTART, every 300 us, while a 16 MB write is read slowly (past the 8 MB the socket
// buffers hold: kern.ipc.maxsockbuf clamps tg_sockbuf's 64 MB) and an 8 MB read is sent slowly
static volatile sig_atomic_t g_sigs;
static void on_usr1(int s) { (void)s; g_sigs++; }
static pthread_t g_main;
static volatile int g_stop_sig;
static void *pester(void *a) {
  (void)a;
  while (!g_stop_sig) { pthread_kill(g_main, SIGUSR1); usleep(300); }
  return NULL;
}
static void c_eintr(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=slowread", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=65536", NULL})) return;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_usr1;   // sa_flags 0: no SA_RESTART, so blocking calls return EINTR
  sigemptyset(&sa.sa_mask);
  sigaction(SIGUSR1, &sa, NULL);
  static uint8_t w[16 << 20], rd[8 << 20];
  fill(w, sizeof(w), 7);
  g_main = pthread_self();
  pthread_t th;
  pthread_create(&th, NULL, pester, NULL);
  sig_atomic_t s0 = g_sigs;
  int rc = C->write(H, 1, 0x200000, w, sizeof(w), 10000);
  sig_atomic_t s1 = g_sigs;
  int rc2 = C->read(H, 1, 0x200000, rd, sizeof(rd), 10000);
  sig_atomic_t s2 = g_sigs;
  g_stop_sig = 1;
  pthread_join(th, NULL);
  CHECK(rc == 0 && s1 - s0 > 50, "a 16 MB write, read by the mock 64 KB per ms, completes under %d signals", (int)(s1 - s0));
  CHECK(rc2 == 0 && s2 - s1 > 50 && !memcmp(w, rd, sizeof(rd)), "an 8 MB read, sent 64 KB per ms, completes under %d signals, every byte right", (int)(s2 - s1));
  CHECK(st() == TG_CONN_OK, "and nothing latched (%s)", sname(st()));
  tg_progress_t p;
  if (C->progress) CHECK(prog(&p) == 0 && p.eintr > 0, "the engine saw and retried %llu EINTRs: the signals landed mid-transfer", (unsigned long long)p.eintr);
  stop();
}

// ===================== H2: every wait bounded =====================

// gap 8: the server takes a request and never answers
static void c_stall(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=0", NULL})) return;
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "the first read is answered");
  uint64_t t0 = tgc_now_ns();
  int rc = cfg_read(0, 4, &v, 300);
  uint64_t el = ms_since(t0);
  CHECK(rc == TG_E_DEAD && el >= 250 && el < 1500, "a reply that never comes: the call returns at its deadline (rc %d, %llu ms)", rc, (unsigned long long)el);
  CHECK(st() == TG_CONN_LATE, "LATE: the stream intact, the reply merely late (%s)", sname(st()));
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.owed == 1 && p.recv_have == 0 && !p.send_partial && p.drainable, "progress: 1 owed, on a boundary, drainable");
  // sticky: every call fails at once and nothing more is sent
  t0 = tgc_now_ns();
  uint32_t w = 1;
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_DEAD, "a call after it is refused");
  CHECK(C->write(H, 0, 0x100, &w, 4, 1000) == TG_E_DEAD, "a posted write is refused");
  CHECK(C->read(H, 0, 0x100, &w, 4, 1000) == TG_E_DEAD, "a read is refused");
  tg_tok_t t;
  if (C->issue) CHECK(C->issue(H, 0, 0x100, 4, &t, 1000) == TG_E_DEAD, "a split read is refused");
  CHECK(ms_since(t0) < 100, "all at once, not after their deadlines (%llu ms)", (unsigned long long)ms_since(t0));
  CHECK(st() == TG_CONN_LATE, "the state is still the first cause (%s)", sname(st()));
  CHECK(mock_reqs() == 2, "nothing after it reached the mock (%d requests)", mock_reqs());
  CHECK(fcntl(g_fd, F_GETFD) != -1, "the engine did not close the fd");
  stop();
}
// the server stops reading during a 24 MB write (past the 8 MB the socket buffers hold): the request is cut, and
// the engine knows where (gap 2's stall)
static void c_send_stall(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=noread", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=0", NULL})) return;
  static uint8_t w[24 << 20];
  fill(w, sizeof(w), 3);
  uint64_t t0 = tgc_now_ns();
  int rc = C->write(H, 1, 0, w, sizeof(w), 300);
  uint64_t el = ms_since(t0);
  CHECK(rc == TG_E_DEAD && el >= 250 && el < 1500, "a write the server stops reading: it returns at its deadline (rc %d, %llu ms)", rc, (unsigned long long)el);
  CHECK(st() == TG_CONN_DESYNC, "DESYNC: a request partly sent (%s)", sname(st()));
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.send_partial && p.send_left > 0 && p.send_payload_left == p.send_left && p.send_req.arg1 == sizeof(w) && p.owed == 0 && p.drainable,
        "progress: header out whole, %llu payload bytes still to go, nothing owed", (unsigned long long)p.send_left);
  stop();
}
// the owner's path: stall -> LATE -> the server answers late -> drain -> bus-master clear on the drained stream,
// while ordinary calls stay refused (design.zh-TW.md, decided 1 and 2)
static void c_drain_rescue(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=700", "MOCK_TG_PCI_COMMAND=0x406", NULL})) return;
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "the first read is answered");
  CHECK(cfg_read(TG_PCI_COMMAND, 2, &v, 200) == TG_E_DEAD && st() == TG_CONN_LATE, "the PCI_COMMAND read is late: LATE");
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_DEAD, "ordinary calls are refused");
  tg_resp_t r;
  tg_req_t rd = RQ(CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0), wr = RQ(CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x402);
  CHECK(C->rescue(H, &rd, &r, 1000) == TG_E_INVAL, "the rescue call is refused while a reply is still owed");
  CHECK(C->drain(H, NULL, 0, 3000) == 0, "the drain waits for the late reply and drops it");
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.owed == 0 && p.recv_have == 0 && !p.send_partial && p.state == TG_CONN_LATE, "drained: nothing owed, on a boundary, still latched LATE");
  CHECK(C->rescue(H, &rd, &r, 1000) == 0 && r.resp0 == 0x406, "the clear's first read: PCI_COMMAND %#llx, bus master on", (unsigned long long)r.resp0);
  CHECK(C->rescue(H, &wr, &r, 1000) == 0, "the clear's write: bus master off");
  CHECK(C->rescue(H, &rd, &r, 1000) == 0 && r.resp0 == 0x402, "the clear's read-back: %#llx", (unsigned long long)r.resp0);
  tg_req_t mm = RQ(CMD_MMIO_READ, 0, 0, 4, 0);
  CHECK(C->rescue(H, &mm, &r, 1000) == TG_E_INVAL, "the rescue call takes only CFG_READ and CFG_WRITE");
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_DEAD && st() == TG_CONN_LATE, "ordinary calls are still refused, the state still LATE");
  CHECK(mock_has("mock: req cmd=4 bar=0 off=0x4 len=2"), "the CFG_WRITE reached the mock");
  stop();
}
// a cut write finished by the drain with the same payload; the data then lands whole
static void c_drain_send(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=noread", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=600", NULL})) return;
  static uint8_t w[24 << 20], rd[24 << 20];
  fill(w, sizeof(w), 11);
  CHECK(C->write(H, 1, 0x100000, w, sizeof(w), 200) == TG_E_DEAD && st() == TG_CONN_DESYNC, "the write is cut: DESYNC");
  CHECK(C->drain(H, NULL, 0, 3000) == TG_E_INVAL, "the drain refuses to finish it without its payload");
  CHECK(C->drain(H, w, sizeof(w) - 4, 3000) == TG_E_INVAL, "or with a payload of another length");
  CHECK(C->drain(H, w, sizeof(w), 5000) == 0, "with the same payload it finishes the message");
  tg_progress_t p;
  CHECK(prog(&p) == 0 && !p.send_partial && p.owed == 0, "nothing partly sent, nothing owed");
  tg_resp_t r;
  tg_req_t rd0 = RQ(CMD_CFG_READ, 0, 0, 4, 0);
  CHECK(C->rescue(H, &rd0, &r, 2000) == 0 && r.resp0 == ID, "a rescue read after it is in step");
  // a fresh session (the mock keeps its BARs) reads the data back
  close(g_fd);
  g_fd = tgc_connect_wait(g_sock, 3000);
  H = C->wrap(g_fd);
  CHECK(C->read(H, 1, 0x100000, rd, sizeof(rd), 5000) == 0 && !memcmp(w, rd, sizeof(w)), "every byte of the 24 MB write landed");
  stop();
}
// The send waits with NOTHING sent. The socket is full but for 20 bytes, less than a header. Expect LATE, not
// DESYNC, no partial header (a split header ends server.c's session, server.c:201), and no reply owed for it. Then
// the owner's path over that voided request: a drain, and a rescue read that a peer thread answers. The engine
// must pass over the dead entry the void left in its owed queue.
static int g_sn_fd;
static size_t g_sn_left;
static volatile int g_sn_extra = -1, g_sn_req_ok;
static void *sn_peer(void *a) {
  (void)a;
  static uint8_t b[1 << 16];
  size_t left = g_sn_left;
  int extra = 0;
  while (left) {
    ssize_t n = recv(g_sn_fd, b, left < sizeof(b) ? left : sizeof(b), 0);
    if (n <= 0) break;
    for (ssize_t i = 0; i < n; i++) extra += b[i] != 0xff;
    left -= (size_t)n;
  }
  tg_req_t q;
  if (!left && tg_recv_all(g_sn_fd, &q, sizeof(q)) == 0 && q.cmd == CMD_CFG_READ && q.arg0 == TG_PCI_COMMAND && q.arg1 == 2) {
    g_sn_req_ok = 1;
    tg_resp_t r = {.status = 0, .resp0 = 0x406, .resp1 = 0};
    tg_send_all(g_sn_fd, &r, sizeof(r));
  }
  g_sn_extra = extra + (int)left;
  return NULL;
}
static void c_send_nothing(void) {
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
  int one = 1, small = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
  static uint8_t junk[1 << 16];
  memset(junk, 0xff, sizeof(junk));
  int fl = fcntl(sv[0], F_GETFL);
  fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
  size_t filled = 0;
  for (;;) { ssize_t n = send(sv[0], junk, sizeof(junk), 0); if (n <= 0) break; filled += (size_t)n; }
  for (;;) { ssize_t n = send(sv[0], junk, 1, 0); if (n <= 0) break; filled += (size_t)n; }   // to the last byte
  fcntl(sv[0], F_SETFL, fl);
  CHECK(recv(sv[1], junk, 20, MSG_WAITALL) == 20, "the peer frees 20 bytes: less than a header");
  g_fd = sv[0];
  H = C->wrap(sv[0]);
  uint64_t t0 = tgc_now_ns();
  int rc = cfg_read(TG_PCI_COMMAND, 2, NULL, 200);
  CHECK(rc == TG_E_DEAD && ms_since(t0) < 1500 && st() == TG_CONN_LATE, "20 bytes free: the call returns at its deadline, LATE (rc %d, %s)", rc, sname(st()));
  tg_progress_t p;
  CHECK(prog(&p) == 0 && !p.send_partial && p.owed == 0 && p.drainable, "no part of the header went out, and nothing is owed for it");
  CHECK(C->drain && C->drain(H, NULL, 0, 200) == 0, "a drain has nothing to do");
  if (C->rescue) {
    g_sn_fd = sv[1];
    g_sn_left = filled - 20;
    pthread_t th;
    pthread_create(&th, NULL, sn_peer, NULL);
    tg_req_t rd = RQ(CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0);
    tg_resp_t r;
    rc = C->rescue(H, &rd, &r, 3000);
    pthread_join(th, NULL);
    CHECK(rc == 0 && r.resp0 == 0x406, "the rescue read, past the voided request, gets the peer's answer (rc %d, %#llx)", rc, (unsigned long long)r.resp0);
    CHECK(g_sn_extra == 0 && g_sn_req_ok, "the peer read only filler, then exactly the rescue's CFG_READ: no part of the voided request");
    CHECK(st() == TG_CONN_LATE, "the state stays LATE");
  }
  close(sv[1]);
  close(sv[0]);
}
static void c_eof(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=eof", "MOCK_TG_FAULT_AT=2", NULL})) return;
  CHECK(cfg_read(0, 4, NULL, 1000) == 0, "the first read is answered");
  uint64_t t0 = tgc_now_ns();
  int rc = cfg_read(0, 4, NULL, 1000);
  CHECK(rc == TG_E_DEAD && ms_since(t0) < 500, "the server ends the session: the call fails at once (rc %d)", rc);
  if (C->progress) {   // the sticky state is the engine's; OLD has none to check
    CHECK(st() == TG_CONN_CLOSED, "CLOSED (%s)", sname(st()));
    tg_progress_t p;
    CHECK(prog(&p) == 0 && !p.drainable, "not drainable");
  }
  stop();
}
// SIGPIPE at its default, a socket without SO_NOSIGPIPE (a socketpair; tg_connect would set it), the peer gone
static void c_sigpipe(void) {
  signal(SIGPIPE, SIG_DFL);
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
  close(sv[1]);
  g_fd = sv[0];
  H = C->wrap(sv[0]);
  int rc = cfg_read(0, 4, NULL, 500);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_CLOSED, "a call to a closed peer fails, CLOSED, and the process is alive (rc %d)", rc);
  close(sv[0]);
}

// ===================== H4: writes over 64 MB =====================

static void c_write_64mb(void) {
  if (start((const char *[]){"MOCK_TG_BAR1_MB=160", NULL})) return;
  const uint64_t N = (64ull << 20) + 8192, OFF = 0x100000;
  uint8_t *w = malloc(N), *rd = malloc(N);
  if (!w || !rd) { CHECK(0, "memory"); free(w); free(rd); stop(); return; }
  fill(w, N, 5);
  int rc = C->write(H, 1, OFF, w, N, 20000);
  CHECK(rc == 0, "a write of 64 MB + 8 KB is sent (rc %d)", rc);
  usleep(200000);
  CHECK(!mock_has("DANGER"), "no request over server.c's 64 MB buffer reached the mock");
  CHECK(mock_has("mock: req cmd=7 bar=1 off=0x100000 len=67108864") && mock_has("mock: req cmd=7 bar=1 off=0x4100000 len=8192"),
        "it went as two messages: 64 MB, then 8 KB");
  static uint8_t a[4096];
  const uint64_t at[3] = {0, (64ull << 20) - 2048, N - 4096};
  int ok = 1;
  for (int i = 0; i < 3; i++) ok &= C->read(H, 1, OFF + at[i], a, sizeof(a), 5000) == 0 && !memcmp(a, w + at[i], sizeof(a));
  CHECK(ok, "the start, the seam at 64 MB and the end read back right");
  CHECK(C->read(H, 1, OFF, rd, N, 20000) == 0 && !memcmp(w, rd, N), "a read of all 64 MB + 8 KB, in chunks, matches");
  free(w);
  free(rd);
  stop();
}
static void c_write_refused(void) {
  if (start(NULL)) return;
  uint32_t v = 0;
  CHECK(C->write(H, 0, UINT64_MAX - 10, &v, 100, 1000) == TG_E_INVAL, "a write whose offset + length wraps is refused here");
  CHECK(C->write(H, 6, 0, &v, 4, 1000) == TG_E_INVAL, "a write to BAR 6 is refused here");
  CHECK(C->read(H, 0, UINT64_MAX - 3, &v, 8, 1000) == TG_E_INVAL, "a read whose offset + length wraps is refused here");
  CHECK(st() == TG_CONN_OK && mock_reqs() == 0, "nothing was sent, nothing latched (%d requests)", mock_reqs());
  stop();
}

// ===================== C1: one conversation, one speaker =====================

// gap 1: a signal handler talks on the session while its thread waits for a reply (the audit probe "reentry")
static volatile int g_h_rc = 99;
static void on_usr2(int s) {
  (void)s;
  tg_req_t q = RQ(CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0);   // the quiesce the probe saw: decode off as well
  tg_resp_t r;
  g_h_rc = C->call(H, &q, &r, NULL, 0, NULL, NULL, 2000);
}
static void *poke_main(void *a) { (void)a; usleep(100000); pthread_kill(g_main, SIGUSR2); return NULL; }
static void c_reentry(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=500", "MOCK_TG_PCI_COMMAND=0x406", NULL})) return;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_usr2;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGUSR2, &sa, NULL);
  g_main = pthread_self();
  pthread_t th;
  pthread_create(&th, NULL, poke_main, NULL);
  uint64_t v = 0;
  int rc = cfg_read(TG_PCI_COMMAND, 2, &v, 3000);
  pthread_join(th, NULL);
  CHECK(g_h_rc == TG_E_BUSY, "the handler's call is refused as busy (rc %d)", g_h_rc);
  CHECK(rc == 0 && v == 0x406, "the interrupted call gets its own reply: PCI_COMMAND %#llx (rc %d)", (unsigned long long)v, rc);
  CHECK(!mock_has("mock: req cmd=4 "), "no CFG_WRITE reached the mock");
  CHECK(cfg_read(TG_PCI_COMMAND, 2, &v, 1000) == 0 && v == 0x406 && st() == TG_CONN_OK, "and the stream is in step after");
  stop();
}
// gap 3: another thread calls while one waits
static volatile int g_t2_rc = 99;
static void *second(void *a) {
  (void)a;
  usleep(100000);
  tg_req_t q = RQ(CMD_CFG_READ, 0, 0, 2, 0);
  tg_resp_t r;
  g_t2_rc = C->call(H, &q, &r, NULL, 0, NULL, NULL, 2000);
  return NULL;
}
static void c_two_threads(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=500", NULL})) return;
  pthread_t th;
  pthread_create(&th, NULL, second, NULL);
  uint64_t v = 0;
  int rc = cfg_read(0, 4, &v, 3000);
  pthread_join(th, NULL);
  CHECK(g_t2_rc == TG_E_BUSY, "the second thread's call is refused as busy (rc %d)", g_t2_rc);
  CHECK(rc == 0 && v == ID, "the first gets its own reply (%#llx)", (unsigned long long)v);
  CHECK(mock_reqs() == 1, "only the first request reached the mock (%d)", mock_reqs());
  stop();
}

// ===================== L1: split reads by token =====================

static void c_tokens(void) {
  if (start(NULL)) return;
  uint32_t init[8], w = 0x5157u, val;
  CHECK(C->read(H, 0, 0x3000, init, sizeof(init), 1000) == 0, "the words before");
  tg_tok_t t[8];
  int ok = 1;
  for (int i = 0; i < 8; i++) {
    ok &= C->issue(H, 0, 0x3000 + 4 * (uint64_t)i, 4, &t[i], 1000) == 0;
    ok &= C->write(H, 0, 0x3000 + 4 * (uint64_t)i, &w, 4, 1000) == 0;   // after the read: it must not see it
  }
  CHECK(ok, "8 split reads issued, a posted write to each word behind each");
  CHECK(C->take(H, t[5], &val, 4, 1000) == 0 && val == init[5], "taken out of order: #5 first, %#x as of its send", val);
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "a call with reads still in flight gets its own reply");
  ok = 1;
  for (int i = 0; i < 8; i++) if (i != 5) { ok &= C->take(H, t[i], &val, 4, 1000) == 0 && val == init[i]; }
  CHECK(ok, "the other 7 match their own words, as of their sends");
  CHECK(C->take(H, t[5], &val, 4, 1000) == TG_E_INVAL, "a second take of a token is refused");
  tg_tok_t bogus = {t[7].seq + 100};
  CHECK(C->take(H, bogus, &val, 4, 1000) == TG_E_INVAL, "a token never issued is refused");
  uint64_t q8 = 0;
  tg_tok_t t8;
  CHECK(C->issue(H, 0, 0x3000, 8, &t8, 1000) == 0 && C->take(H, t8, &q8, 8, 1000) == 0 && (uint32_t)q8 == w, "an 8-byte split read sees the posted writes before it");
  CHECK(C->take(H, t8, &q8, 4, 1000) == TG_E_INVAL, "a take with another length than issued is refused");
  tg_tok_t many[TG_PIPE_SLOTS + 1];
  int issued = 0, rc = 0;
  for (int i = 0; i <= TG_PIPE_SLOTS && (rc = C->issue(H, 0, 0x3000, 4, &many[i], 1000)) == 0; i++) issued++;
  CHECK(issued == TG_PIPE_SLOTS && rc == TG_E_FULL, "%d reads in flight at most, then TG_E_FULL with nothing sent (%d, rc %d)", TG_PIPE_SLOTS, issued, rc);
  ok = 1;
  for (int i = 0; i < issued; i++) ok &= C->take(H, many[i], &val, 4, 1000) == 0 && val == w;
  CHECK(ok && st() == TG_CONN_OK, "all of them taken, in step");
  stop();
}
// one thread issues and posts, another takes: the two halves at once, as icudad's two directions are
static volatile int g_tk_bad, g_tk_n;
static tg_tok_t g_tk[2000];
static volatile int g_tk_issued;
static void *taker(void *a) {
  (void)a;
  for (int i = 0; i < 2000; i++) {
    while (g_tk_issued <= i) usleep(10);
    uint32_t v = 0;
    if (C->take(H, g_tk[i], &v, 4, 5000) != 0 || v != 0xa0000000u + (uint32_t)i) g_tk_bad++;
    g_tk_n++;
  }
  return NULL;
}
static void c_tokens_threads(void) {
  if (start(NULL)) return;
  pthread_t th;
  pthread_create(&th, NULL, taker, NULL);
  int ok = 1;
  for (int i = 0; i < 2000; i++) {
    uint32_t v = 0xa0000000u + (uint32_t)i;
    ok &= C->write(H, 0, 0x4000 + 4 * (uint64_t)(i % 64), &v, 4, 5000) == 0;
    int rc;
    while ((rc = C->issue(H, 0, 0x4000 + 4 * (uint64_t)(i % 64), 4, &g_tk[i], 5000)) == TG_E_FULL) usleep(50);
    ok &= rc == 0;
    __atomic_store_n(&g_tk_issued, i + 1, __ATOMIC_RELEASE);
  }
  pthread_join(th, NULL);
  CHECK(ok && g_tk_n == 2000 && !g_tk_bad && st() == TG_CONN_OK, "2000 write + split read pairs from one thread, taken by another: all right (%d bad)", g_tk_bad);
  stop();
}

// ===================== the follow-up: latch per chunk, the refused session, O_NONBLOCK =====================

// D1: a latch from the other half lands while a multi-chunk write is inside its first chunk. No later chunk may
// start, and the write must not report success. Thread B takes a split read the mock answers with status 7
// (BROKEN) 50 ms in; the mock holds the first 64 MB chunk open for 300 ms (MOCK_TG_WRITE_LAG_MS).
static tg_tok_t g_wl_tok;
static volatile int g_wl_go, g_wl_rc = 99;
static void *wl_taker(void *a) {
  (void)a;
  while (!__atomic_load_n(&g_wl_go, __ATOMIC_ACQUIRE)) usleep(100);
  usleep(50000);
  uint32_t v = 0;
  g_wl_rc = C->take(H, g_wl_tok, &v, 4, 5000);
  return NULL;
}
static void c_write_after_latch(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=badstatus", "MOCK_TG_FAULT_AT=1", "MOCK_TG_BAR1_MB=160", "MOCK_TG_WRITE_LAG_MS=300", NULL})) return;
  const uint64_t N = (64ull << 20) + 4096, OFF = 0x100000;
  uint8_t *w = malloc(N);
  if (!w) { CHECK(0, "memory"); stop(); return; }
  fill(w, N, 21);
  CHECK(C->issue(H, 1, 0, 4, &g_wl_tok, 1000) == 0, "a split read issued (the mock will answer it status 7)");
  pthread_t th;
  pthread_create(&th, NULL, wl_taker, NULL);
  __atomic_store_n(&g_wl_go, 1, __ATOMIC_RELEASE);
  uint64_t sent = 12345;
  int rc = C->writes(H, 1, OFF, w, N, &sent, 20000);
  pthread_join(th, NULL);
  CHECK(g_wl_rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "the other thread's take got status 7: BROKEN (rc %d, %s)", g_wl_rc, sname(st()));
  usleep(500000);   // whatever the write sent has reached the mock's log by now
  CHECK(mock_has("mock: req cmd=7 bar=1 off=0x100000 len=67108864"), "the first chunk went: its send began before the latch");
  CHECK(!mock_has("off=0x4100000 len=4096"), "the second chunk's header never went out after the latch");
  CHECK(rc == TG_E_DEAD && sent == 64ull << 20, "the write reports the latch, not success, and the bytes that went: the first chunk (rc %d, %llu sent)", rc,
        (unsigned long long)sent);
  free(w);
  stop();
}

// ...the latch landing inside the LAST chunk (here the only one, 24 MB, past the 8 MB the socket holds): every
// byte goes, and still the write must not report success
static void c_write_last_latch(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=badstatus", "MOCK_TG_FAULT_AT=1", "MOCK_TG_WRITE_LAG_MS=300", NULL})) return;
  static uint8_t w[24 << 20];
  fill(w, sizeof(w), 25);
  CHECK(C->issue(H, 1, 0, 4, &g_wl_tok, 1000) == 0, "a split read issued (the mock will answer it status 7)");
  pthread_t th;
  pthread_create(&th, NULL, wl_taker, NULL);
  __atomic_store_n(&g_wl_go, 1, __ATOMIC_RELEASE);
  uint64_t sent = 12345;
  int rc = C->writes(H, 1, 0, w, sizeof(w), &sent, 20000);
  pthread_join(th, NULL);
  CHECK(g_wl_rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "the other thread's take latched BROKEN (rc %d, %s)", g_wl_rc, sname(st()));
  usleep(300000);
  CHECK(mock_has("mock: req cmd=7 bar=1 off=0 len=25165824"), "the chunk went: its send began before the latch");
  CHECK(rc == TG_E_DEAD && sent == sizeof(w), "TG_E_DEAD, not 0, with every byte reported sent (rc %d, %llu)", rc, (unsigned long long)sent);
  stop();
}
// A take on another thread, waiting for the first of two replies, while the send half latches (a write cut at its
// deadline: DESYNC). When the first reply comes, the take stops there instead of reading on to its own.
static tg_tok_t g_tl_tok;
static volatile int g_tl_rc = 99;
static void *tl_taker(void *a) {
  (void)a;
  uint32_t v = 0;
  g_tl_rc = C->take(H, g_tl_tok, &v, 4, 5000);
  return NULL;
}
static void c_take_after_latch(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=noread", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=1500", NULL})) return;
  tg_tok_t t1;
  CHECK(C->issue(H, 0, 0x100, 4, &t1, 1000) == 0 && C->issue(H, 0, 0x104, 4, &g_tl_tok, 1000) == 0, "two split reads issued");
  pthread_t th;
  pthread_create(&th, NULL, tl_taker, NULL);   // takes the second: it must read the first reply on the way
  static uint8_t w[24 << 20];
  fill(w, sizeof(w), 27);
  CHECK(C->write(H, 1, 0, w, sizeof(w), 300) == TG_E_DEAD && st() == TG_CONN_DESYNC, "a write cut at its deadline latches DESYNC (%s)", sname(st()));
  pthread_join(th, NULL);
  CHECK(g_tl_rc == TG_E_DEAD, "the take stopped at the reply boundary after the latch (rc %d)", g_tl_rc);
  tg_progress_t p;
  CHECK(prog(&p) == 0 && p.owed == 1, "its own reply is still owed, for the drain (%u owed)", p.owed);
  stop();
}

// D2: server.c with no driver (server.c:192-196) answers the session's first request, whatever it is, with
// send_error's message and ends the session. That is the peer refusing the session: CLOSED, the message kept.
// The first request a posted write: nothing is owed when the refusal comes, and the next call finds it.
// The write's header and payload are two sends, and server.c's refusal follows ONE recv of a header, so a server that
// is scheduled between them closes before the payload: the write then fails itself, with the same refusal (seen under
// load: 12 of 144 parallel ASan runs, rc TG_E_DEAD, CLOSED, server.c's message). Either order is the peer's to pick;
// what is checked is that each ends CLOSED with the message.
static void c_refused_write(void) {
  if (start((const char *[]){"MOCK_TG_NODRIVER=1", NULL})) return;
  uint32_t v = 0x1234;
  int wrc = C->write(H, 0, 0x100, &v, 4, 1000);
  CHECK(wrc == 0 || (wrc == TG_E_DEAD && st() == TG_CONN_CLOSED), "a 4-byte write goes whole, or meets the refusal itself (rc %d, %s)",
        wrc, sname(st()));
  usleep(100000);   // the refusal is on the socket by now, and the mock gone
  uint64_t c = 0;
  int rc = cfg_read(0, 4, &c, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_CLOSED, "the next call finds the refusal: CLOSED (rc %d, %s)", rc, sname(st()));
  CHECK(strstr(why(), "refused the session") && strstr(why(), "Driver not available."), "the cause keeps server.c's message (%s)", why());
  tg_progress_t p;
  CHECK(prog(&p) == 0 && !p.drainable, "not drainable: the session is over");
  stop();
}
// ...the same with a split read issued behind the write before the refusal came: it is at the head of the stream
// with a request owed, and must not be taken as that request's reply (MOCK_TG_NODRIVER_MS holds the reply back)
static void c_refused_race(void) {
  if (start((const char *[]){"MOCK_TG_NODRIVER=1", "MOCK_TG_NODRIVER_MS=150", NULL})) return;
  uint32_t v = 0x1234;
  tg_tok_t t = {0};
  CHECK(C->write(H, 0, 0x100, &v, 4, 1000) == 0 && C->issue(H, 0, 0x100, 4, &t, 1000) == 0, "a write, then a split read behind it");
  int rc = C->take(H, t, &v, 4, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_CLOSED, "the take finds the refusal, not its reply: CLOSED (rc %d, %s)", rc, sname(st()));
  CHECK(strstr(why(), "refused the session") && strstr(why(), "Driver not available."), "the cause keeps server.c's message (%s)", why());
  stop();
}
// The first request a call: its reply IS the refusal. Status 1 with the message as its tail, and CLOSED.
static void c_refused_call(void) {
  if (start((const char *[]){"MOCK_TG_NODRIVER=1", NULL})) return;
  char msg[300] = {0};
  size_t tl = 0;
  tg_req_t q = RQ(CMD_MAP_BAR, 0, 0, 0, 0);
  tg_resp_t r;
  int rc = C->call(H, &q, &r, msg, sizeof(msg), &tl, NULL, 1000);
  CHECK(rc == 1 && r.status == 1 && tl == r.resp0 && tl > 20 && !strncmp(msg, "Driver not available.", 21), "status 1, the message as the tail (rc %d, %zu bytes)", rc, tl);
  CHECK(st() == TG_CONN_CLOSED && strstr(why(), "Driver not available."), "and CLOSED, with the message (%s: %s)", sname(st()), why());
  uint64_t c = 0;
  CHECK(cfg_read(0, 4, &c, 1000) == TG_E_DEAD, "the next call is refused");
  stop();
}
// A first write bigger than the socket holds: its send fails (EPIPE) once the server has gone, with the refusal
// waiting in the receive buffer. It is read there, so the cause is the refusal, not the broken pipe.
static void c_refused_big_write(void) {
  if (start((const char *[]){"MOCK_TG_NODRIVER=1", NULL})) return;
  static uint8_t w[24 << 20];
  fill(w, sizeof(w), 23);
  int rc = C->write(H, 1, 0, w, sizeof(w), 3000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_CLOSED, "the write fails: CLOSED (rc %d, %s)", rc, sname(st()));
  CHECK(strstr(why(), "refused the session") && strstr(why(), "Driver not available."), "the cause is the refusal (%s)", why());
  stop();
}

// D3: O_NONBLOCK is on the open file description, shared with dups. Cleared through a dup, every call is refused
// before any I/O (a blocking send cannot be bounded); nothing latches, and once it is back calls work.
static void c_nonblock_lost(void) {
  if (start(NULL)) return;
  tg_tok_t t0 = {0};
  CHECK(C->issue(H, 0, 0x100, 4, &t0, 1000) == 0, "a split read issued before (request 1)");
  int d = dup(g_fd);
  int fl = fcntl(d, F_GETFL);
  CHECK(d >= 0 && fl != -1 && (fl & O_NONBLOCK) && fcntl(d, F_SETFL, fl & ~O_NONBLOCK) == 0, "O_NONBLOCK cleared through a dup");
  uint64_t v = 0;
  uint32_t x = 1;
  tg_tok_t t;
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_INVAL, "a call is refused");
  CHECK(C->write(H, 0, 0x100, &x, 4, 1000) == TG_E_INVAL, "a write is refused");
  CHECK(C->read(H, 0, 0x100, &x, 4, 1000) == TG_E_INVAL, "a read is refused");
  CHECK(C->issue(H, 0, 0x100, 4, &t, 1000) == TG_E_INVAL, "a split read is refused");
  CHECK(C->drain(H, NULL, 0, 1000) == TG_E_INVAL, "a drain is refused");
  CHECK(C->take(H, t0, &x, 4, 1000) == TG_E_INVAL, "a take is refused");
  tg_req_t rq = RQ(CMD_CFG_READ, 0, 0, 4, 0);
  tg_resp_t r;
  CHECK(C->rescue(H, &rq, &r, 1000) == TG_E_INVAL, "a rescue call is refused");
  CHECK(st() == TG_CONN_OK && mock_reqs() == 1, "nothing latched, nothing more sent (%s, %d requests)", sname(st()), mock_reqs());
  CHECK(fcntl(d, F_SETFL, fl) == 0 && C->take(H, t0, &x, 4, 1000) == 0 && cfg_read(0, 4, &v, 1000) == 0 && v == ID, "with O_NONBLOCK back, calls work");
  close(d);
  stop();
}

// A write cut in a LATER chunk: progress names that chunk (send_req.arg0 = off + the bytes before it), the drain
// takes that chunk's payload, src + (send_req.arg0 - off), and the chunks after it are never sent. Three chunks:
// 64 MB, 64 MB (cut: the mock stops reading after its header), 4 KB (never sent).
static void c_drain_chunk2(void) {
  if (start((const char *[]){"MOCK_TG_FAULT=noread", "MOCK_TG_FAULT_AT=3", "MOCK_TG_FAULT_ARG=4000", "MOCK_TG_BAR1_MB=160", NULL})) return;
  const uint64_t CH = 64ull << 20, N = 2 * CH + 4096, OFF = 0x100000, PIECE = 16ull << 20;
  uint8_t *w = malloc(N), *rd = malloc(PIECE);
  static uint8_t before[4096], after[4096];
  if (!w || !rd) { CHECK(0, "memory"); free(w); free(rd); stop(); return; }
  fill(w, N, 29);
  CHECK(C->read(H, 1, OFF + 2 * CH, before, sizeof(before), 2000) == 0, "the third chunk's range, before (request 1)");
  uint64_t sent = 0;
  int rc = C->writes(H, 1, OFF, w, N, &sent, 2500);   // requests 2 and 3: the mock stops reading after the second header
  tg_progress_t p;
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_DESYNC && sent == CH, "the write is cut: DESYNC, one whole chunk sent (rc %d, %s, %llu)", rc, sname(st()), (unsigned long long)sent);
  CHECK(prog(&p) == 0 && p.send_partial && p.send_req.arg0 == OFF + CH && p.send_req.arg1 == CH && p.send_payload_left > 0 && p.send_payload_left < CH,
        "progress names the second chunk: off %#llx len %llu, %llu bytes of it left", (unsigned long long)p.send_req.arg0, (unsigned long long)p.send_req.arg1,
        (unsigned long long)p.send_payload_left);
  CHECK(p.send_req.arg0 - OFF == sent && C->drain(H, w + sent, p.send_req.arg1, 20000) == 0, "the drain finishes it from src + sent (= src + send_req.arg0 - off)");
  close(g_fd);
  g_fd = tgc_connect_wait(g_sock, 3000);
  H = C->wrap(g_fd);
  int ok = 1;
  for (uint64_t o = 0; o < 2 * CH; o += PIECE) ok &= C->read(H, 1, OFF + o, rd, PIECE, 10000) == 0 && !memcmp(w + o, rd, PIECE);
  CHECK(ok, "both 64 MB chunks landed, byte for byte");
  CHECK(C->read(H, 1, OFF + 2 * CH, after, sizeof(after), 2000) == 0 && !memcmp(before, after, sizeof(after)), "the third chunk never went: its range is unchanged");
  char s[96];
  snprintf(s, sizeof(s), "cmd=7 bar=1 off=%#llx len=4096", (unsigned long long)(OFF + 2 * CH));
  CHECK(!mock_has(s), "and no request for it reached the mock");
  free(w);
  free(rd);
  stop();
}

// ===================== tg_resp_check, rule by rule (no mock) =====================

static void c_resp_table(void) {
  // first: the request is the session's first (the only one server.c's refusal can answer, server.c:192-196)
  struct { uint8_t cmd; uint32_t bar; uint64_t a0, a1; int first; uint8_t st; uint64_t r0, r1; int verdict; uint64_t tail; int fd; const char *what; } T[] = {
    {CMD_CFG_READ, 0, 0, 4, 0, 0, ID, 0, TG_RESP_OK, 0, 0, "CFG_READ 4 bytes"},
    {CMD_CFG_READ, 0, 4, 2, 0, 0, 0x10000, 0, TG_RESP_BAD, 0, 0, "CFG_READ 2 bytes, 17-bit value"},
    {CMD_CFG_READ, 0, 4, 1, 0, 0, 0x100, 0, TG_RESP_BAD, 0, 0, "CFG_READ 1 byte, 9-bit value"},
    {CMD_CFG_READ, 0, 0, 4, 0, 0, 0x100000000ull, 0, TG_RESP_BAD, 0, 0, "CFG_READ 4 bytes, 33-bit value"},
    {CMD_CFG_READ, 0, 0, 3, 0, 0, 1, 0, TG_RESP_BAD, 0, 0, "CFG_READ size 3 (the dext fills nothing), value 1"},
    {CMD_CFG_READ, 0, 0, 0x100000002ull, 0, 0, 0xffff, 0, TG_RESP_OK, 0, 0, "CFG_READ size truncated to uint32 as the dext does (2)"},
    {CMD_CFG_READ, 0, 0, 4, 0, 0, 1, 7, TG_RESP_BAD, 0, 0, "CFG_READ with resp1 set"},
    {CMD_CFG_WRITE, 0, 4, 2, 0, 0, 0, 0, TG_RESP_OK, 0, 0, "CFG_WRITE"},
    {CMD_CFG_WRITE, 0, 4, 2, 0, 0, 5, 0, TG_RESP_BAD, 0, 0, "CFG_WRITE with resp0 set"},
    {CMD_RESET, 0, 0, 0, 0, 0, 0, 1, TG_RESP_BAD, 0, 0, "RESET with resp1 set"},
    {CMD_RESIZE_BAR, 0, 0, 0, 0, 0, 0, 0, TG_RESP_OK, 0, 0, "RESIZE_BAR"},
    {CMD_RESIZE_BAR, 0, 0, 0, 0, 1, 0, 0, TG_RESP_BAD, 0, 0, "RESIZE_BAR status 1 (server.c:228-229 always answers 0)"},
    {CMD_RESIZE_BAR, 0, 0, 0, 1, 1, 0, 0, TG_RESP_BAD, 0, 0, "RESIZE_BAR status 1 on the first request, no message"},
    {CMD_MAP_BAR, 0, 0, 0, 0, 0, 0x100000000ull, 16u << 20, TG_RESP_OK, 0, 0, "MAP_BAR"},
    {CMD_MAP_BAR, 5, 0, 0, 0, 0, 0x100000000ull, 16u << 20, TG_RESP_OK, 0, 0, "MAP_BAR of BAR 5"},
    {CMD_MAP_BAR, 6, 0, 0, 0, 0, 0x100000000ull, 16u << 20, TG_RESP_BAD, 0, 0, "MAP_BAR of BAR 6 answered status 0 (map_bar fails it, :122)"},
    {CMD_MAP_BAR, 6, 0, 0, 0, 1, 0, 0, TG_RESP_OK, 0, 0, "MAP_BAR of BAR 6 answered status 1"},
    {CMD_MAP_SYSMEM_FD, 0, 100, 0, 0, 0, 0x4000, 3, TG_RESP_OK, 0, 1, "MAP_SYSMEM_FD 100 bytes -> 16 KB, one fd"},
    {CMD_MAP_SYSMEM_FD, 0, 0x5001, 0, 0, 0, 0x6000, 0, TG_RESP_OK, 0, 1, "MAP_SYSMEM_FD rounded up to the page"},
    {CMD_MAP_SYSMEM_FD, 0, 0x5001, 0, 0, 0, 0x5000, 0, TG_RESP_BAD, 0, 1, "MAP_SYSMEM_FD short of the size asked"},
    {CMD_MAP_SYSMEM_FD, 0, 0x5000, 0, 0, 0, 0x8000, 0, TG_RESP_BAD, 0, 1, "MAP_SYSMEM_FD bigger than server.c allocates"},
    {CMD_MAP_SYSMEM_FD, 0, 0x5000, 0, 0, 0, 0x5000, TG_MAX_SYSMEM, TG_RESP_BAD, 0, 1, "MAP_SYSMEM_FD index 128"},
    {CMD_MAP_SYSMEM_FD, 0, 0x5000, 0, 0, 1, 0, 0, TG_RESP_OK, 0, 0, "MAP_SYSMEM_FD refused: no fd"},
    {CMD_MMIO_READ, 0, 0, 8, 0, 0, 8, 0, TG_RESP_OK, 8, 0, "MMIO_READ 8"},
    {CMD_MMIO_READ, 0, 0, 8, 0, 0, 4, 0, TG_RESP_BROKEN, 8, 0, "MMIO_READ 8 answered 4"},
    {CMD_MMIO_READ, 0, 0, 8, 0, 0, 8, 1, TG_RESP_BAD, 8, 0, "MMIO_READ with resp1 set"},
    {CMD_MMIO_READ, 0, 0, 8, 0, 1, 0, 0, TG_RESP_OK, 0, 0, "MMIO_READ refused"},
    {CMD_CFG_READ, 0, 0, 4, 1, 1, 95, 0, TG_RESP_REFUSED, 95, 0, "the first request answered with server.c's 95-byte message: refused"},
    {CMD_CFG_READ, 0, 0, 4, 0, 1, 95, 0, TG_RESP_BROKEN, 95, 0, "a message on a request other than the first"},
    {CMD_MAP_BAR, 0, 0, 0, 1, 1, 95, 0, TG_RESP_REFUSED, 95, 0, "refused on a first MAP_BAR"},
    {CMD_RESIZE_BAR, 0, 0, 0, 1, 1, 95, 0, TG_RESP_REFUSED, 95, 0, "refused on a first RESIZE_BAR (before its status rule)"},
    {CMD_MMIO_WRITE, 0, 0, 4, 1, 1, 95, 0, TG_RESP_REFUSED, 95, 0, "refused on a first posted write (server.c reads one header whatever it is)"},
    {CMD_MMIO_WRITE, 0, 0, 4, 0, 1, 95, 0, TG_RESP_BROKEN, 95, 0, "a message answering a posted write that was not first"},
    {CMD_CFG_READ, 0, 0, 4, 1, 1, TG_MAX_ERRMSG, 0, TG_RESP_REFUSED, TG_MAX_ERRMSG, 0, "refusal message of TG_MAX_ERRMSG"},
    {CMD_CFG_READ, 0, 0, 4, 1, 1, TG_MAX_ERRMSG + 1, 0, TG_RESP_BROKEN, TG_TAIL_UNKNOWN, 0, "error message of TG_MAX_ERRMSG + 1, even first"},
    {CMD_CFG_READ, 0, 0, 4, 1, 1, 95, 4, TG_RESP_BAD, 95, 0, "a first-request message with resp1 set (send_error leaves it 0)"},
    {CMD_CFG_READ, 0, 0, 4, 1, 1, 0, 0, TG_RESP_OK, 0, 0, "the first request refused the ordinary way: status 1, no message"},
    {CMD_CFG_READ, 0, 0, 4, 0, 1, 0, 9, TG_RESP_BAD, 0, 0, "error with resp1 set"},
    {CMD_CFG_READ, 0, 0, 4, 0, 2, 0, 0, TG_RESP_BROKEN, 0, 0, "status 2"},
    {CMD_MMIO_WRITE, 0, 0, 4, 0, 0, 0, 0, TG_RESP_BROKEN, 0, 0, "a reply to a posted write"},
    {CMD_MMIO_WRITE, 0, 0, 4, 1, 0, 0, 0, TG_RESP_BROKEN, 0, 0, "a status-0 reply to a first posted write"},
    {CMD_SYSMEM_READ, 0, 0, 4, 0, 0, 0, 0, TG_RESP_BROKEN, 0, 0, "status 0 for a command server.c does not handle"},
    {CMD_SYSMEM_READ, 0, 0, 4, 0, 1, 0, 0, TG_RESP_OK, 0, 0, "status 1 for a command server.c does not handle"},
  };
  for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
    tg_req_t q = RQ(T[i].cmd, T[i].bar, T[i].a0, T[i].a1, 0);
    tg_resp_t r = {.status = T[i].st, .resp0 = T[i].r0, .resp1 = T[i].r1};
    uint64_t tail = 12345;
    int fd = -1;
    const char *why = NULL;
    int v = tg_resp_check(&q, &r, T[i].first, &tail, &fd, &why);
    CHECK(v == T[i].verdict && tail == T[i].tail && fd == T[i].fd && why && (v == TG_RESP_OK) == !*why,
          "%s: verdict %d tail %#llx fd %d (%s)", T[i].what, v, (unsigned long long)tail, fd, why ? why : "null");
  }
}

// ===================== through icudad: the engine against its real peer =====================

static void v_fd_ok(void) { g_via = 1; c_fd_ok(); }
static void v_tokens(void) { g_via = 1; c_tokens(); }
static void v_write_64mb(void) { g_via = 1; c_write_64mb(); }
static void v_split(void) { g_via = 1; c_split(); }
// a reply out of contract but framed (a too-wide config value): an upstream protocol violation. icudad forwards
// nothing of it and drops the client (which sees the connection end: CLOSED), runs the clear on the drained stream,
// re-wraps the connection (no DMA was mapped) and serves the next client in step. (Phase 0 forwarded it as framed.)
static void v_bad_reply(void) {
  g_via = 1;
  if (start((const char *[]){"MOCK_TG_FAULT=cfgwide", "MOCK_TG_FAULT_AT=1", NULL})) return;
  int rc = cfg_read(4, 2, NULL, 1000);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_CLOSED, "the client is dropped, nothing of the reply forwarded (rc %d, %s)", rc, sname(st()));
  usleep(100000);
  CHECK(tgc_log_has(g_ilog, "is out of contract (") && tgc_log_has(g_ilog, "a config value wider than the size read"), "icudad logged it as out of contract");
  CHECK(tgc_log_has(g_ilog, "read back 0x0002") && tgc_log_has(g_mlog, "PCI_COMMAND=0x0002 after CFG_WRITE"), "and ran the clear");
  int status;
  CHECK(!tgc_wait_exit(&g_ip, 100, &status), "icudad is still up");
  close(g_fd);
  g_fd = tgc_connect_wait(g_isock, 3000);
  H = C->wrap(g_fd);
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 2000) == 0 && v == ID, "and serves the next client in step");
  stop();
}
// server.c's refusal through icudad: icudad frames it against the first request it forwarded (first = 1), logs it,
// forwards it as framed, then loses its upstream and exits as before; the client sees status 1, the message, CLOSED
static void v_refused(void) {
  g_via = 1;
  c_refused_call();
  CHECK(tgc_log_has(g_ilog, "upstream refused the session"), "icudad logged the refusal");
}
// an error message over TG_MAX_ERRMSG: the upstream's framing is lost, nothing can be drained, so icudad is WEDGED:
// it never closes the upstream (design.zh-TW.md, decided 2; phase 0 exited 1 here), and the next client gets the
// refusal shape, which the engine reports as CLOSED with icudad's message
static void v_long_error(void) {
  g_via = 1;
  if (start((const char *[]){"MOCK_TG_FAULT=longerr", "MOCK_TG_FAULT_AT=1", "MOCK_TG_FAULT_ARG=5000", NULL})) return;
  int rc = cfg_read(0, 4, NULL, 2000);
  CHECK(rc == TG_E_DEAD, "the client's call fails (rc %d, %s)", rc, sname(st()));
  usleep(300000);
  int status = 0;
  CHECK(!tgc_wait_exit(&g_ip, 100, &status), "icudad is still up");
  CHECK(tgc_log_has(g_ilog, "WEDGED") && tgc_log_has(g_ilog, "cannot be drained") && tgc_log_has(g_ilog, "an error message longer than TG_MAX_ERRMSG"),
        "WEDGED, saying why");
  CHECK(!tgc_log_has(g_mlog, "mock: client disconnected"), "the upstream is still open");
  close(g_fd);
  g_fd = tgc_connect_wait(g_isock, 3000);
  H = C->wrap(g_fd);
  char m[512] = {0};
  size_t tl = 0;
  tg_req_t q = RQ(CMD_CFG_READ, 0, 0, 4, 0);
  tg_resp_t r;
  rc = C->call(H, &q, &r, m, sizeof(m) - 1, &tl, NULL, 3000);
  CHECK(rc == 1 && st() == TG_CONN_CLOSED && strstr(why(), "WEDGED") && strstr(m, "WEDGED"), "a new client is refused: CLOSED, with icudad's message (rc %d, %s: %s)", rc, sname(st()), why());
  stop();
}

// ===================== the run =====================

// ===================== tg_conn_set_stop: the owner's stop flag =====================

// set before a call: nothing of the call is sent, the connection latches BROKEN with the flag as its cause
static void c_stop_flag(void) {
#ifndef CONNTEST_OLD_ONLY
  if (start(NULL)) return;
  static _Atomic int flag;
  atomic_store(&flag, 0);
  tg_conn_set_stop(H, &flag);
  uint64_t v = 0;
  CHECK(cfg_read(0, 4, &v, 1000) == 0 && v == ID, "with the flag clear the session works");
  int before = mock_reqs();
  atomic_store(&flag, 1);
  CHECK(cfg_read(0, 4, &v, 1000) == TG_E_DEAD, "with it set a call is refused");
  uint32_t w = 1;
  tg_tok_t t;
  CHECK(C->write(H, 0, 0x100, &w, 4, 1000) == TG_E_DEAD && C->issue(H, 0, 0x100, 4, &t, 1000) == TG_E_DEAD, "so are a write and a split read");
  CHECK(st() == TG_CONN_BROKEN && strstr(why(), "stop flag") != NULL, "BROKEN, the flag its cause (%s: %s)", sname(st()), why());
  CHECK(mock_reqs() == before, "and not one request reached the mock (%d, %d before)", mock_reqs(), before);
  stop();
#endif
}
// set by another thread during a 200 MB write (four messages, the mock taking 150 ms before each payload): no message
// starts after it; the one under way may be cut
#ifndef CONNTEST_OLD_ONLY
static _Atomic int g_stop;
static void *stop_later(void *a) { (void)a; usleep(200000); atomic_store(&g_stop, 1); return NULL; }
#endif
static void c_stop_mid_write(void) {
#ifndef CONNTEST_OLD_ONLY
  if (start((const char *[]){"MOCK_TG_BAR1_MB=256", "MOCK_TG_WRITE_LAG_MS=150", NULL})) return;
  atomic_store(&g_stop, 0);
  tg_conn_set_stop(H, &g_stop);
  static uint8_t w[200 << 20];
  uint64_t sent = 0;
  pthread_t th;
  pthread_create(&th, NULL, stop_later, NULL);
  int rc = C->writes(H, 1, 0, w, sizeof(w), &sent, 10000);
  pthread_join(th, NULL);
  usleep(30000);
  char needle[32];
  snprintf(needle, sizeof(needle), "req cmd=%u ", (unsigned)CMD_MMIO_WRITE);
  int writes = count_lines(g_mlog, needle);
  CHECK(rc == TG_E_DEAD && st() == TG_CONN_BROKEN, "the write stopped on the flag (rc %d, %s)", rc, sname(st()));
  CHECK(sent < sizeof(w), "before its end (%llu of %zu bytes in whole messages)", (unsigned long long)sent, sizeof(w));
  CHECK(writes >= 1 && (uint64_t)writes <= sent / TG_MAX_PAYLOAD + 1, "no message started after the flag: %d MMIO_WRITE headers for %llu MB sent whole",
        writes, (unsigned long long)(sent >> 20));
  stop();
#endif
}

enum { RED, GREEN, NEWONLY };
typedef struct { const char *name; void (*fn)(void); int old; const char *note; int timeout_ms; } tcase_t;
static const tcase_t CASES[] = {
  {"long_error", c_long_error, RED, "H1, gap 6", 0},
  {"error_300", c_error_300, GREEN, "gap 6; OLD reads all of it (tgc take_tail); red only in macuda pci_tinygpu.c:256-258", 0},
  {"huge_error", c_huge_error, RED, "H1, gap 6/8: OLD waits for 2^40 bytes", 0},
  {"bad_status", c_bad_status, RED, "H1", 0},
  {"mmio_len", c_mmio_len, RED, "H1, gap 7", 0},
  {"cfg_wide", c_cfg_wide, RED, "H1 (reply contract)", 0},
  {"unsolicited", c_unsolicited, RED, "H1 (a reply no request asked for)", 0},
  {"fd_ok", c_fd_ok, RED, "fds close-on-exec (M3)", 0},
  {"fd_split", c_fd_split, RED, "gap 5: OLD wants the fd reply in one 17-byte recvmsg", 0},
  {"fd_missing", c_fd_missing, RED, "H1, gap 9", 0},
  {"fd_extra", c_fd_extra, RED, "H1, gap 9", 0},
  {"fd_on_error", c_fd_on_error, RED, "gap 9", 0},
  {"fd_on_cfg", c_fd_on_cfg, RED, "H1 (fd exactly when expected)", 0},
  {"dma_size", c_dma_size, RED, "gap 9, M3", 0},
  {"split", c_split, GREEN, "H1; OLD's blocking loops reassemble; guards the non-blocking engine", 0},
  {"short", c_short, RED, "H1, gap 6: OLD waits forever", 0},
  {"eintr", c_eintr, GREEN, "gap 4; OLD tg_send_all/tg_recv_all retry EINTR (tg.c:114-132); red only in macuda pci_tinygpu.c:239, :284-286", 0},
  {"stall", c_stall, RED, "H2, gap 8: OLD waits forever", 0},
  {"send_stall", c_send_stall, RED, "H2, C1 shape 2: OLD blocks in send forever", 0},
  {"drain_rescue", c_drain_rescue, NEWONLY, "the owner's drain and clear: no old API", 0},
  {"drain_send", c_drain_send, NEWONLY, "finishing a cut request: no old API", 0},
  {"send_nothing", c_send_nothing, RED, "H2: OLD blocks in send forever (20 bytes free, less than a header)", 0},
  {"eof", c_eof, GREEN, "OLD fails the call at once too; the sticky CLOSED is checked on NEW only", 0},
  {"sigpipe", c_sigpipe, RED, "SIGPIPE: OLD's send() raises it", 0},
  {"write_64mb", c_write_64mb, RED, "H4, gap 10", 60000},
  {"write_refused", c_write_refused, RED, "H4, M4 (gap 11)", 0},
  {"reentry", c_reentry, RED, "C1 shape 1, gap 1 (the probe)", 0},
  {"two_threads", c_two_threads, RED, "C1 shape 3, gap 3", 0},
  {"tokens", c_tokens, NEWONLY, "L1, gap 21: OLD has one implicit FIFO, no tokens", 0},
  {"tokens_threads", c_tokens_threads, NEWONLY, "the two halves at once: no old API", 0},
  {"resp_table", c_resp_table, NEWONLY, "tg_resp_check rule by rule: no old function", 0},
  {"write_after_latch", c_write_after_latch, NEWONLY, "a latch mid-write stops the next chunk: split reads, no old API", 60000},
  {"write_last_latch", c_write_last_latch, NEWONLY, "a latch in the last chunk: split reads, no old API", 0},
  {"take_after_latch", c_take_after_latch, NEWONLY, "a take stops at a send-half latch: no old API", 0},
  {"refused_write", c_refused_write, NEWONLY, "server.c:192-196 after a posted write: OLD has no state", 0},
  {"refused_race", c_refused_race, NEWONLY, "server.c:192-196 with a split read behind: no old API", 0},
  {"refused_call", c_refused_call, NEWONLY, "server.c:192-196 answering a call: OLD has no state", 0},
  {"refused_big_write", c_refused_big_write, NEWONLY, "server.c:192-196 under a big write: OLD has no state", 0},
  {"nonblock_lost", c_nonblock_lost, NEWONLY, "the O_NONBLOCK contract: OLD blocks by design", 0},
  {"drain_chunk2", c_drain_chunk2, NEWONLY, "finishing a cut later chunk: no old API", 60000},
  {"via_fd_ok", v_fd_ok, NEWONLY, "through icudad (the engine and icudad together)", 0},
  {"via_split", v_split, NEWONLY, "through icudad", 0},
  {"via_tokens", v_tokens, NEWONLY, "through icudad", 0},
  {"via_write_64mb", v_write_64mb, NEWONLY, "through icudad", 60000},
  {"via_bad_reply", v_bad_reply, NEWONLY, "icudad drops the client on an out-of-contract reply, then clears", 0},
  {"via_refused", v_refused, NEWONLY, "server.c:192-196 through icudad: icudad's first and bar", 0},
  {"via_long_error", v_long_error, NEWONLY, "an implausible error length: icudad WEDGED, the upstream kept open", 0},
  {"stop_flag", c_stop_flag, NEWONLY, "tg_conn_set_stop: no old API", 0},
  {"stop_mid_write", c_stop_mid_write, NEWONLY, "tg_conn_set_stop under a write: no old API", 20000},
};
#define NCASES ((int)(sizeof(CASES) / sizeof(CASES[0])))
#define CASE_TIMEOUT_MS 8000

// run one case in a child: its own process group (so a hung case's mock dies with it), counts back on a pipe
static int run_case(const tcase_t *t, int *nchecks, int *nfails) {
  int pp[2];
  if (pipe(pp)) return -1;
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    setpgid(0, 0);
    close(pp[0]);
    checks = fails = 0;
    t->fn();
    char b[64];
    int n = snprintf(b, sizeof(b), "%d %d\n", checks, fails);
    if (write(pp[1], b, (size_t)n) != n) _exit(3);
    fflush(stdout);
    _exit(0);
  }
  close(pp[1]);
  if (pid < 0) { close(pp[0]); return -1; }
  setpgid(pid, pid);
  int status = 0, done = 0, limit = t->timeout_ms ? t->timeout_ms : CASE_TIMEOUT_MS;
  for (int waited = 0; waited < limit; waited += 10) {
    if (waitpid(pid, &status, WNOHANG) == pid) { done = 1; break; }
    usleep(10000);
  }
  if (!done) {
    kill(-pid, SIGKILL);
    waitpid(pid, &status, 0);
    printf("  FAIL %s: HUNG, killed after %d ms\n", t->name, limit);
  }
  kill(-pid, SIGKILL);   // anything the case left behind (its mock)
  char b[64] = {0};
  ssize_t n = read(pp[0], b, sizeof(b) - 1);
  close(pp[0]);
  *nchecks = *nfails = 0;
  if (done && WIFSIGNALED(status)) printf("  FAIL %s: died by signal %d\n", t->name, WTERMSIG(status));
  if (n > 0 && sscanf(b, "%d %d", nchecks, nfails) == 2 && done && WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
  *nchecks += 1;
  *nfails += 1;   // a hang, a crash or a lost report is one failed check
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: conntest BUILD_DIR [--old] [CASE...]\n"); return 2; }
  int nsel = 0;
  const char *sel[64];
  for (int i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--old")) g_old = 1;
    else if (nsel < 64) sel[nsel++] = argv[i];
  }
#ifdef CONNTEST_OLD_ONLY
  if (!g_old) { fprintf(stderr, "conntest: built without the engine; only --old runs\n"); return 2; }
#endif
  C = &OLD;
#ifndef CONNTEST_OLD_ONLY
  if (!g_old) C = &NEW;
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);
  if (tgc_mkdtemp(g_dir, sizeof(g_dir))) { perror("mkdtemp"); return 1; }
  char fake[400];
  snprintf(fake, sizeof(fake), "%s/faketmp/", g_dir);   // never the real ${TMPDIR}: any guard computes this one
  mkdir(fake, 0700);
  setenv("TMPDIR", fake, 1);
  snprintf(g_mock, sizeof(g_mock), "%s/mock_tg", argv[1]);
  snprintf(g_icudad, sizeof(g_icudad), "%s/icudad", argv[1]);
  printf("conntest (%s client): working in %s\n", C->name, g_dir);
  int total = 0, failed = 0, bad = 0;
  for (int i = 0; i < NCASES; i++) {
    const tcase_t *t = &CASES[i];
    int pick = !nsel;
    for (int k = 0; k < nsel; k++) pick |= !strcmp(sel[k], t->name);
    if (!pick) continue;
    if (g_old && t->old == NEWONLY) { printf("%-15s skipped on OLD: %s\n", t->name, t->note); continue; }
    printf("%s\n", t->name);
    int nc = 0, nf = 0;
    run_case(t, &nc, &nf);
    total += nc;
    failed += nf;
    if (g_old) {
      int as_expected = t->old == RED ? nf > 0 : nf == 0;
      printf("  -> %s on OLD: %d of %d checks failed; expected %s (%s)%s\n", nf ? "RED" : "green", nf, nc, t->old == RED ? "RED" : "green", t->note,
             as_expected ? "" : "  <-- NOT AS EXPECTED");
      bad += !as_expected;
    }
  }
  if (g_old) {
    printf("conntest --old: %d checks run, %d failed; %d case(s) not as expected (logs in %s)\n", total, failed, bad, g_dir);
    return bad || !total ? 1 : 0;
  }
  printf("conntest: %d checks run, %d failed (logs in %s)\n", total, failed, g_dir);
  return failed || !total ? 1 : 0;
}
