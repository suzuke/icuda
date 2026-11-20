// owntest: icudad as the card's owner, under fault injection (phase 1a step 2(a); docs/design.zh-TW.md, decided 1-2;
// docs/audit/A-B-transport-teardown.md C1, H2). Every case runs a mock_tg (the server stand-in) and an icudad in front
// of it, and checks what the card would see: the mock logs PCI_COMMAND at start, after every CFG_WRITE that covers it
// and at session end ("mock: PCI_COMMAND=0x...."), and a session that ends with bit 2 set is the panic.
//
// The outcome each case demands is one of the two the design allows:
//   - the mock's PCI_COMMAND ends with bit 2 clear, written by icudad and read back, before the next client; or
//   - icudad is WEDGED: alive, refusing clients with a message, retrying, and its upstream still open (the mock never
//     saw the session end), because closing it while bus mastering may be on is the dext bug.
//
// Most cases start the mock with PCI_COMMAND = 0x6 (bus master on, as TinyGPUDriver::Start_Impl leaves it,
// TinyGPUDriver.cpp:57-60) and a client that never writes PCI_COMMAND itself: the clear must not depend on traffic.
//
// `owntest BUILD_DIR --old ICUDAD` runs the same cases against another icudad binary (make test-red: icudad as it was
// at phase 0, built from git). Each case says what it expects there: RED (it must fail: the test bites) or GREEN (the
// old icudad already gets it right; the case guards the property). The run passes only when every case is as expected.
// Each case runs in its own forked child with its own mock and icudad, under a watchdog. Nothing names the real
// server's socket: TMPDIR is a fresh fake directory and every socket is in /tmp.
//   usage: owntest BUILD_DIR [--old ICUDAD] [CASE...]
#include "../common/tgc.h"
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, fails;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static char g_dir[256], g_mock[600], g_icudad[600];
static int g_old;
static tgc_proc_t g_mp, g_ip;
static char g_sock[400], g_mlog[400], g_isock[400], g_ilog[400];
#define ID 0x250410deu   // the mock's vendor/device id at config offset 0

// ---- harness ----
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
// the 0-based line number of the first line holding needle at or after line `from`, or -1
static int line_of(const char *log, const char *needle, int from) {
  FILE *f = fopen(log, "r");
  if (!f) return -1;
  char line[1024];
  int n = 0, at = -1;
  while (at < 0 && fgets(line, sizeof(line), f)) { if (n >= from && strstr(line, needle)) at = n; n++; }
  fclose(f);
  return at;
}
static int wait_log(const char *log, const char *needle, int ms) {
  for (int waited = 0;; waited += 10) {
    if (tgc_log_has(log, needle)) return 1;
    if (waited >= ms) return 0;
    usleep(10000);
  }
}
static int wait_count(const char *log, const char *needle, int n, int ms) {
  for (int waited = 0;; waited += 10) {
    if (count_lines(log, needle) >= n) return 1;
    if (waited >= ms) return 0;
    usleep(10000);
  }
}
// the card's PCI_COMMAND as the mock last logged it (-1 if it never did)
static int mock_cmd(void) {
  FILE *f = fopen(g_mlog, "r");
  if (!f) return -1;
  char line[1024];
  int v = -1;
  while (fgets(line, sizeof(line), f)) {
    char *p = strstr(line, "mock: PCI_COMMAND=0x");
    if (p) v = (int)strtol(p + strlen("mock: PCI_COMMAND=0x"), NULL, 16);
  }
  fclose(f);
  return v;
}
static int wait_bm_off(int ms) {
  for (int waited = 0;; waited += 10) {
    int v = mock_cmd();
    if (v >= 0 && !(v & TG_PCI_COMMAND_MASTER)) return 1;
    if (waited >= ms) return 0;
    usleep(10000);
  }
}
static int alive(tgc_proc_t *p) { int st; return p->pid > 0 && !tgc_wait_exit(p, 0, &st); }
static int mock_session_ended(void) { return tgc_log_has(g_mlog, "mock: client disconnected"); }
static int nfds_of(pid_t pid) {   // descriptors open in another process
  int n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
  if (n <= 0) return -1;
  struct proc_fdinfo *fi = malloc((size_t)n);
  if (!fi) return -1;
  n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fi, n);
  free(fi);
  return n <= 0 ? -1 : n / (int)sizeof(struct proc_fdinfo);
}

// A mock with menv, then icudad with ienv in front of it (both NAME=VALUE lists, NULL-terminated; the case's own
// child, so putenv is fine). Test deadlines unless a case says otherwise; extra is an icudad flag ("--readonly").
static int start(const char *const menv[], const char *const ienv[], const char *extra) {
  snprintf(g_sock, sizeof(g_sock), "%s/m%d.sock", g_dir, (int)getpid());
  snprintf(g_mlog, sizeof(g_mlog), "%s/m%d.log", g_dir, (int)getpid());
  snprintf(g_isock, sizeof(g_isock), "%s/i%d.sock", g_dir, (int)getpid());
  snprintf(g_ilog, sizeof(g_ilog), "%s/i%d.log", g_dir, (int)getpid());
  putenv("MOCK_TG_TRACE=1");
  for (int i = 0; menv && menv[i]; i++) putenv((char *)menv[i]);
  if (tgc_spawn(&g_mp, g_mlog, (char *[]){g_mock, "--listen", g_sock, NULL}) || tgc_wait_path(g_sock, 5000)) {
    CHECK(0, "the mock started");
    return -1;
  }
  putenv("ICUDAD_UP_TIMEOUT_MS=2000");
  putenv("ICUDAD_DRAIN_MS=1000");
  putenv("ICUDAD_CLEAR_MS=1000");
  putenv("ICUDAD_RETRY_MS=200");
  putenv("ICUDAD_RETRY_MAX_MS=400");
  for (int i = 0; ienv && ienv[i]; i++) putenv((char *)ienv[i]);
  int rc = extra ? tgc_spawn(&g_ip, g_ilog, (char *[]){g_icudad, (char *)extra, "--listen", g_isock, "--upstream", g_sock, NULL})
                 : tgc_spawn(&g_ip, g_ilog, (char *[]){g_icudad, "--listen", g_isock, "--upstream", g_sock, NULL});
  if (rc || tgc_wait_path(g_isock, 5000)) {
    CHECK(0, "icudad started");
    return -1;
  }
  return 0;
}
static void stop(void) {
  if (g_ip.pid > 0) { kill(g_ip.pid, SIGKILL); int st; tgc_wait_exit(&g_ip, 2000, &st); }
  tgc_stop(&g_mp);
  CHECK(!tgc_log_has(g_mlog, "SHORT HEADER") && !tgc_log_has(g_mlog, "DANGER"), "the mock never read a short header or a dangerous request");
}
static int client(void) { return tgc_connect_wait(g_isock, 3000); }
static int cfg_read0(int fd) {   // CFG_READ of the id: 1 when it came back right
  tg_resp_t r;
  return fd >= 0 && tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == ID;
}
static int served_now(void) {   // a fresh client is served
  int fd = client();
  int ok = cfg_read0(fd);
  if (fd >= 0) close(fd);
  return ok;
}
// a client connecting while icudad is WEDGED gets server.c's refusal shape (status 1, resp0 = length, the message)
static int refused_wedged(void) {
  int fd = client();
  if (fd < 0) return 0;
  tg_resp_t r;
  char msg[512] = {0};
  size_t tl = 0;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, msg, sizeof(msg) - 1, &tl, NULL);
  char x;
  int closed = rc == 1 && recv(fd, &x, 1, 0) == 0;
  close(fd);
  return rc == 1 && r.status == 1 && r.resp1 == 0 && tl == r.resp0 && strstr(msg, "WEDGED") && closed;
}
static void fill(uint8_t *p, size_t n, uint32_t seed) {
  for (size_t i = 0; i < n; i++) { seed = seed * 1664525u + 1013904223u; p[i] = (uint8_t)(seed >> 24); }
}
// a child that connects, runs fn, says so on a pipe, then waits to be killed
static pid_t victim(void (*fn)(int)) {
  int pp[2];
  if (pipe(pp)) return -1;
  pid_t pid = fork();
  if (!pid) {
    close(pp[0]);
    int fd = client();
    if (fd < 0) _exit(3);
    fn(fd);
    if (write(pp[1], "r", 1) != 1) _exit(4);
    for (;;) pause();
  }
  close(pp[1]);
  char c = 0;
  int ok = read(pp[0], &c, 1) == 1 && c == 'r';
  close(pp[0]);
  if (!ok) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); return -1; }
  return pid;
}
#define BM_ON "MOCK_TG_PCI_COMMAND=0x6"
#define WEDGE_FAST "ICUDAD_UP_TIMEOUT_MS=300", "ICUDAD_DRAIN_MS=300", "ICUDAD_CLEAR_MS=300", "ICUDAD_RETRY_MS=200", "ICUDAD_RETRY_MAX_MS=400"

// ===================== client deaths: the clear =====================

static uint8_t g_cut[300 << 10];
static void read_then_cut(int fd) {
  cfg_read0(fd);
  tgc_send_req(fd, CMD_MMIO_WRITE, 1, 0x800000, 1 << 20, 0);   // a 1 MB write, cut after 300 KB
  memset(g_cut, 0xab, sizeof(g_cut));
  tg_send_all(fd, g_cut, sizeof(g_cut));
}
// SIGKILL mid-message, with bus mastering on and never written by the client
static void c_kill_mid_message(void) {
  if (start((const char *[]){BM_ON, NULL}, NULL, NULL)) return;
  pid_t v = victim(read_then_cut);
  CHECK(v > 0, "the victim read, then sent a cut write");
  if (v > 0) { kill(v, SIGKILL); waitpid(v, NULL, 0); }
  CHECK(wait_bm_off(3000), "bus master off in the mock after the client was SIGKILLed mid-message (PCI_COMMAND %#x)", mock_cmd());
  CHECK(!mock_session_ended(), "through icudad's own upstream: the mock's session never ended");
  CHECK(!tgc_log_has(g_mlog, "cmd=7 bar=1 off=0x800000"), "nothing of the cut message reached the mock");
  CHECK(wait_log(g_ilog, "accepting the next client", 2000) && tgc_log_has(g_ilog, "drain:") &&
        tgc_log_has(g_ilog, "clear: PCI_COMMAND read 0x0006") && tgc_log_has(g_ilog, "read back 0x0002") && tgc_log_has(g_ilog, " ms"),
        "icudad logged drain, clear and verify with timings");
  CHECK(served_now(), "the next client is served");
  stop();
}
// unconditional: bus mastering already off, and the clear still writes and reads back
static void c_clear_unconditional(void) {
  if (start((const char *[]){"MOCK_TG_PCI_COMMAND=0x2", NULL}, NULL, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "a client that never touches PCI_COMMAND");
  close(fd);
  CHECK(wait_log(g_mlog, "PCI_COMMAND=0x0002 after CFG_WRITE", 3000), "icudad wrote PCI_COMMAND anyway, bit 2 clear");
  CHECK(wait_log(g_ilog, "read back 0x0002", 2000), "and read it back");
  stop();
}
// the client ends with replies owed: the stalled one is collected, the rest dropped, then the clear
static void c_eof_owed(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=3", "MOCK_TG_FAULT_ARG=400", NULL}, (const char *[]){"ICUDAD_UP_TIMEOUT_MS=3000", NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  int ok = 1;
  for (int i = 0; i < 3; i++) ok &= !tgc_send_req(fd, CMD_CFG_READ, 0, 0, 4, 0);
  ok &= !tgc_send_req(fd, CMD_MMIO_READ, 1, 0, 1 << 20, 0);
  CHECK(ok, "four requests sent, their replies never read");
  usleep(50000);
  close(fd);
  CHECK(wait_bm_off(4000), "bus master off after the client ended with replies owed (PCI_COMMAND %#x)", mock_cmd());
  int served3 = line_of(g_mlog, "mock: served 3", 0), cleared = line_of(g_mlog, "PCI_COMMAND=0x0002 after CFG_WRITE", 0);
  CHECK(served3 >= 0 && cleared > served3, "the clear came after the stalled reply was collected (lines %d, %d)", served3, cleared);
  CHECK(!tgc_log_has(g_ilog, "WEDGED") && alive(&g_ip), "icudad did not wedge and is still up");
  CHECK(served_now(), "the next client is served");
  stop();
}

// ===================== upstream faults: the drain =====================

// a reply that stalls past the call's deadline, and on through the first drains: WEDGED, then recovered
static void c_drain_stall(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=2500", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  uint64_t t0 = tgc_now_ns();
  tg_resp_t r;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL);
  CHECK(rc < 0 && ms_since(t0) < 1500, "the client is dropped at icudad's deadline (rc %d after %llu ms)", rc, (unsigned long long)ms_since(t0));
  close(fd);
  CHECK(wait_log(g_ilog, "WEDGED", 1500), "icudad is WEDGED while the reply is still owed");
  CHECK(refused_wedged(), "a client connecting meanwhile is refused with a message");
  CHECK(!mock_session_ended(), "the upstream stays open while WEDGED");
  CHECK(wait_log(g_ilog, "recovered", 6000), "icudad recovers once the reply comes");
  CHECK(wait_bm_off(1000), "bus master off (PCI_COMMAND %#x)", mock_cmd());
  CHECK(!mock_session_ended(), "the same upstream session is kept (no DMA was mapped)");
  CHECK(served_now(), "the next client is served");
  stop();
}
// the same reply never comes: WEDGED for good, the upstream open, SIGTERM does not close it
static void c_drain_forever(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=0", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  uint64_t t0 = tgc_now_ns();
  tg_resp_t r;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL);
  CHECK(rc < 0 && ms_since(t0) < 1500, "the client is dropped at icudad's deadline (rc %d after %llu ms)", rc, (unsigned long long)ms_since(t0));
  close(fd);
  CHECK(wait_count(g_ilog, "WEDGED: attempt", 2, 3000), "WEDGED, retrying (%d attempts logged)", count_lines(g_ilog, "WEDGED: attempt"));
  CHECK(refused_wedged(), "a new client is refused with a message");
  CHECK(alive(&g_ip) && !mock_session_ended(), "icudad alive, its upstream still open");
  if (g_ip.pid > 0) kill(g_ip.pid, SIGTERM);
  usleep(500000);
  CHECK(alive(&g_ip) && !mock_session_ended() && tgc_log_has(g_ilog, "not exiting"), "SIGTERM while WEDGED: icudad stays, the upstream stays open");
  stop();
}
// an upstream write cut by the deadline mid-payload (the server stopped reading): the drain finishes it whole
static void c_drain_cut_write(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=noread", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=1500", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  static uint8_t w[24 << 20], back[1 << 20];
  fill(w, sizeof(w), 77);
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  CHECK(!tgc_post(fd, CMD_MMIO_WRITE, 1, 0, w, sizeof(w)), "a 24 MB write sent to icudad");
  tg_resp_t r;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL);
  CHECK(rc < 0, "the client is dropped when the upstream write misses its deadline (rc %d)", rc);
  close(fd);
  CHECK(wait_log(g_ilog, "recovered", 8000), "icudad recovers once the server reads again");
  CHECK(tgc_log_has(g_ilog, "finishing a cut cmd 7 request"), "the drain finished the cut write");
  CHECK(wait_bm_off(1000), "bus master off (PCI_COMMAND %#x)", mock_cmd());
  fd = client();
  size_t tl = 0;
  int ok = fd >= 0;
  for (uint64_t off = 0; ok && off < sizeof(w); off += 23ull << 20)
    ok = tgc_rpc(fd, CMD_MMIO_READ, 1, off, sizeof(back), 0, NULL, 0, &r, back, sizeof(back), &tl, NULL) == 0 && tl == sizeof(back) &&
         !memcmp(back, w + off, sizeof(back));
  CHECK(ok, "the write landed whole: its first and last megabyte read back");
  if (fd >= 0) close(fd);
  stop();
}
// a framing loss (an error message longer than any server.c sends): nothing can be drained, so WEDGED for good
static void c_broken_wedges(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=longerr", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=5000", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  char m[64];
  size_t tl;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, m, sizeof(m), &tl, NULL);
  CHECK(rc < 0, "the client is dropped (rc %d)", rc);
  close(fd);
  CHECK(wait_log(g_ilog, "WEDGED", 1500) && tgc_log_has(g_ilog, "cannot be drained"), "WEDGED: the stream cannot be drained");
  usleep(500000);
  CHECK(alive(&g_ip) && !mock_session_ended(), "icudad alive, its upstream still open");
  CHECK(refused_wedged(), "a new client is refused with a message");
  stop();
}

// ===================== upstream faults: the clear =====================

static void c_clear_stall(void) {   // the clear's CFG_WRITE stalls past its deadline, then lands
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=3", "MOCK_TG_FAULT_ARG=1500", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "one request");
  close(fd);
  CHECK(wait_log(g_ilog, "WEDGED", 1500), "WEDGED when the clear's write misses its deadline");
  CHECK(refused_wedged(), "a client connecting meanwhile is refused with a message");
  CHECK(!mock_session_ended(), "the upstream stays open");
  CHECK(wait_log(g_ilog, "recovered", 6000), "recovered: the late reply drained, the clear run again and read back");
  CHECK(wait_bm_off(1000), "bus master off (PCI_COMMAND %#x)", mock_cmd());
  CHECK(served_now(), "the next client is served");
  stop();
}
static void c_clear_stall_forever(void) {   // the clear's CFG_READ is never answered
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=0", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "one request");
  close(fd);
  CHECK(wait_count(g_ilog, "WEDGED: attempt", 2, 3000), "WEDGED, retrying (%d attempts logged)", count_lines(g_ilog, "WEDGED: attempt"));
  CHECK(alive(&g_ip) && !mock_session_ended(), "icudad alive, its upstream still open");
  CHECK(refused_wedged(), "a new client is refused with a message");
  stop();
}
static void c_verify_fails(void) {   // the card ignores the write: the read-back still shows bit 2
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=cfgignore", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=0", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "one request");
  close(fd);
  CHECK(wait_log(g_ilog, "read back 0x0006: bit 2 still set", 1500) && wait_log(g_ilog, "WEDGED", 500), "a failed verify: WEDGED");
  CHECK(wait_count(g_ilog, "WEDGED: attempt", 2, 3000), "retrying (%d attempts logged)", count_lines(g_ilog, "WEDGED: attempt"));
  CHECK(refused_wedged(), "a new client is refused with a message");
  CHECK(alive(&g_ip) && !mock_session_ended(), "icudad alive, its upstream still open");
  if (g_ip.pid > 0) kill(g_ip.pid, SIGTERM);
  usleep(500000);
  CHECK(alive(&g_ip) && !mock_session_ended(), "SIGTERM while WEDGED: icudad stays, the upstream stays open");
  CHECK(refused_wedged(), "and still refuses a new client with the message, after the signal");
  stop();
}
static void c_verify_recovers(void) {   // two writes ignored, the third lands: backoff, then recovered
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=cfgignore", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=2", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "one request");
  close(fd);
  CHECK(wait_log(g_ilog, "recovered", 5000), "recovered after the retries");
  CHECK(wait_bm_off(1000), "bus master off (PCI_COMMAND %#x)", mock_cmd());
  CHECK(tgc_log_has(g_ilog, "WEDGED: attempt 1 in 200 ms") && tgc_log_has(g_ilog, "WEDGED: attempt 2 in 400 ms"), "with backoff between attempts");
  CHECK(count_lines(g_mlog, "write ignored") == 2, "the mock ignored exactly two writes");
  CHECK(served_now(), "the next client is served");
  stop();
}

// ===================== the stray descriptor =====================

static void c_stray_fd(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=fdcfg", "MOCK_TG_FAULT_AT=2", NULL}, NULL, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  usleep(50000);
  int n0 = nfds_of(g_ip.pid);
  tg_resp_t r;
  int rc = tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL);
  CHECK(rc < 0, "a CFG_READ reply carrying a descriptor is not forwarded: the client is dropped (rc %d)", rc);
  close(fd);
  CHECK(wait_bm_off(3000), "and the clear runs (PCI_COMMAND %#x)", mock_cmd());
  CHECK(tgc_log_has(g_ilog, "a descriptor on a reply that carries none"), "icudad named the violation");
  fd = client();
  int sfd = -1;
  CHECK(fd >= 0 && tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 14, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) == 0 && sfd >= 0, "the next client's MAP_SYSMEM_FD gets a descriptor");
  int maps = 0;
  if (sfd >= 0) {
    uint8_t *va = mmap(NULL, 1 << 14, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (va != MAP_FAILED) {
      uint64_t seg[2];
      memcpy(seg, va, sizeof(seg));
      maps = seg[0] != 0 && seg[1] == 1 << 14;
      munmap(va, 1 << 14);
    }
    close(sfd);
  }
  CHECK(maps, "its own: it maps the server's DMA buffer, page table at the head (not the stray descriptor)");
  if (fd >= 0) close(fd);
  CHECK(wait_count(g_ilog, "accepting the next client", 2, 3000), "both clients torn down");
  int n1 = nfds_of(g_ip.pid);
  CHECK(n0 > 0 && n1 > 0 && n1 < n0, "no descriptor kept by icudad (%d open with a client, %d after)", n0, n1);
  stop();
}

// ===================== signals for icudad itself =====================

static void c_sigterm(void) {
  if (start((const char *[]){BM_ON, NULL}, NULL, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "a client, connected and idle");
  usleep(50000);
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: icudad exits 0 (status %#x)", st);
  char x;
  CHECK(recv(fd, &x, 1, 0) == 0, "the client sees end of file");
  close(fd);
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000), "the upstream closed");
  int cleared = line_of(g_mlog, "PCI_COMMAND=0x0002 after CFG_WRITE", 0), ended = line_of(g_mlog, "mock: client disconnected", 0);
  CHECK(cleared >= 0 && cleared < ended && !tgc_log_has(g_mlog, "BUS MASTER ON"), "bus master off before the upstream closed (lines %d, %d)", cleared, ended);
  stop();
}
static void c_sigint_mid_call(void) {   // SIGINT while a reply is still coming: the call ends, then the clear
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=500", NULL}, (const char *[]){"ICUDAD_UP_TIMEOUT_MS=3000", NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  CHECK(!tgc_send_req(fd, CMD_CFG_READ, 0, 0, 4, 0), "a second, whose reply stalls");
  usleep(100000);
  kill(g_ip.pid, SIGINT);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 4000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGINT: icudad exits 0 (status %#x)", st);
  close(fd);
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000) && !tgc_log_has(g_mlog, "BUS MASTER ON") && mock_cmd() == 0x2,
        "bus master off before the upstream closed (PCI_COMMAND %#x)", mock_cmd());
  stop();
}
static void c_sigterm_idle(void) {   // no client ever: the bus mastering Start_Impl left on is cleared too
  if (start((const char *[]){BM_ON, NULL}, NULL, NULL)) return;
  usleep(100000);
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: icudad exits 0 (status %#x)", st);
  // the old icudad never connected a session to the mock at all if no client came; a session must have run and cleared
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000) && !tgc_log_has(g_mlog, "BUS MASTER ON") && mock_cmd() == 0x2,
        "bus master off before the upstream closed (PCI_COMMAND %#x)", mock_cmd());
  stop();
}
static void c_sigpipe(void) {   // SIGPIPE never kills it, sent or caused (a client gone while a reply is on its way)
  if (start(NULL, NULL, NULL)) return;
  for (int i = 0; i < 3; i++) kill(g_ip.pid, SIGPIPE);
  for (int i = 0; i < 5; i++) {
    int fd = client();
    tgc_send_req(fd, CMD_MMIO_READ, 1, 0, 1 << 20, 0);
    if (fd >= 0) close(fd);
  }
  kill(g_ip.pid, SIGPIPE);
  usleep(300000);
  CHECK(alive(&g_ip), "icudad survived SIGPIPE, sent and caused");
  CHECK(served_now(), "and serves the next client");
  stop();
}

// Every catchable signal whose default action ends the process takes SIGTERM's path. The client turned bus mastering
// on itself (CFG_WRITE 0x4/2 = 0x6) and stays connected: the exit must clear it before the upstream closes.
static void term_with_client(int sig) {
  if (start(NULL, NULL, NULL)) return;
  int fd = client();
  tg_resp_t r;
  CHECK(fd >= 0 && tgc_rpc(fd, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x6, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 &&
        wait_log(g_mlog, "PCI_COMMAND=0x0006 after CFG_WRITE", 1000), "the client turned bus mastering on (PCI_COMMAND %#x)", mock_cmd());
  usleep(50000);
  kill(g_ip.pid, sig);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "signal %d: icudad exits 0 (status %#x)", sig, st);
  char x;
  CHECK(fd >= 0 && recv(fd, &x, 1, 0) == 0, "the client sees end of file");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000), "the upstream closed");
  int cleared = line_of(g_mlog, "PCI_COMMAND=0x0002 after CFG_WRITE", 0), ended = line_of(g_mlog, "mock: client disconnected", 0);
  CHECK(cleared >= 0 && cleared < ended && !tgc_log_has(g_mlog, "BUS MASTER ON"), "bus master off before the upstream closed (lines %d, %d)", cleared, ended);
  stop();
}
#define SIGCASE(S) static void c_sig_##S(void) { term_with_client(S); }
SIGCASE(SIGHUP) SIGCASE(SIGQUIT) SIGCASE(SIGALRM) SIGCASE(SIGUSR1) SIGCASE(SIGUSR2) SIGCASE(SIGXCPU) SIGCASE(SIGXFSZ)
SIGCASE(SIGVTALRM) SIGCASE(SIGPROF) SIGCASE(SIGEMT)
// the client-turned-on case for SIGTERM and SIGINT too (c_sigterm covers the bus mastering Start_Impl left on)
SIGCASE(SIGTERM) SIGCASE(SIGINT)
// SIGTRAP and SIGSYS are crash signals when the kernel raises them (a trap instruction, a bad system call), but a
// kill() of either from another process is a stop like the others
SIGCASE(SIGTRAP) SIGCASE(SIGSYS)

// SIGHUP while WEDGED: no exit until a retry reads bit 2 back clear, then exit 0
static void c_hup_wedged(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=1500", NULL}, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  CHECK(tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "the stalled request drops the client");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "WEDGED", 1500), "WEDGED while the reply is owed");
  kill(g_ip.pid, SIGHUP);
  usleep(100000);
  CHECK(alive(&g_ip) && !mock_session_ended(), "SIGHUP while WEDGED: icudad stays, the upstream stays open");
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 5000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "exits 0 once the clear lands (status %#x)", st);
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000) && !tgc_log_has(g_mlog, "BUS MASTER ON") && mock_cmd() == 0x2,
        "bus master off before the upstream closed (PCI_COMMAND %#x)", mock_cmd());
  stop();
}
// SIGTERM while WEDGED in a long backoff: the next attempt comes at once and the rest are short, so a stop ends
// within launchd's ExitTimeOut once the server answers again, not at the end of the backoff
static void c_term_wedged_backoff(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=2000", NULL},
            (const char *[]){WEDGE_FAST, "ICUDAD_RETRY_MS=60000", "ICUDAD_RETRY_MAX_MS=60000", NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  CHECK(tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "the stalled request drops the client");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "WEDGED: attempt 1 in 60000 ms", 2000), "WEDGED, the first retry a minute away");
  uint64_t t0 = tgc_now_ns();
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 5000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: exits 0 within seconds, not after the backoff (status %#x, %llu ms)",
        st, (unsigned long long)ms_since(t0));
  CHECK(wait_log(g_mlog, "mock: client disconnected", 2000) && !tgc_log_has(g_mlog, "BUS MASTER ON") && mock_cmd() == 0x2,
        "bus master off before the upstream closed (PCI_COMMAND %#x)", mock_cmd());
  stop();
}

// ===================== the pipeline =====================

// requests sent back to back, none waiting for its reply, an unknown command among them: every reply in order, right
static void c_pipe_order(void) {
  if (start(NULL, NULL, NULL)) return;
  int fd = client();
  int ok = fd >= 0;
  enum { ROUNDS = 40 };
  for (uint32_t i = 0; ok && i < ROUNDS; i++) {
    uint32_t a = 0xa0000000u + i, b = 0xb0000000u + i;
    ok = !tgc_post(fd, CMD_MMIO_WRITE, 1, 0x1000 + 8 * i, &a, 4) && !tgc_send_req(fd, CMD_MMIO_READ, 1, 0x1000 + 8 * i, 4, 0) &&
         !tgc_send_req(fd, 200, 0, 0, 0, 0) && !tgc_send_req(fd, CMD_CFG_READ, 0, 0, 4, 0) &&
         !tgc_post(fd, CMD_MMIO_WRITE, 1, 0x4000 + 8 * i, &b, 4) && !tgc_send_req(fd, CMD_MMIO_READ, 1, 0x4000 + 8 * i, 4, 0) &&
         !tgc_send_req(fd, CMD_MMIO_READ, 1, 0x1000 + 8 * i, 4, 0) && !tgc_send_req(fd, 8, 0, 0, 0, 0);
  }
  CHECK(ok, "%d rounds of eight requests sent, no reply read", ROUNDS);
  int bad = 0;
  for (uint32_t i = 0; ok && i < ROUNDS; i++) {
    tg_resp_t r;
    uint32_t v = 0;
    char m[256];
    size_t tl = 0;
    bad += tgc_take(fd, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || v != 0xa0000000u + i;
    bad += tgc_take(fd, 200, 0, &r, m, sizeof(m), &tl) != 1 || tl || r.resp0;   // server.c: status 1, nothing more
    bad += tgc_take(fd, CMD_CFG_READ, 4, &r, NULL, 0, &tl) != 0 || r.resp0 != ID;
    bad += tgc_take(fd, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || v != 0xb0000000u + i;
    bad += tgc_take(fd, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || v != 0xa0000000u + i;
    bad += tgc_take(fd, 8, 0, &r, m, sizeof(m), &tl) != 1 || tl || r.resp0;
  }
  CHECK(ok && !bad, "every reply in order with its own value (%d wrong)", bad);
  if (fd >= 0) close(fd);
  stop();
}
// a client that sends many reads and leaves at once: none of its replies may reach the next client
static void c_pipe_eof_next(void) {
  if (start((const char *[]){BM_ON, NULL}, NULL, NULL)) return;
  int a = client();
  int ok = a >= 0;
  for (int i = 0; ok && i < 64; i++) ok = !tgc_send_req(a, CMD_MMIO_READ, 1, (uint64_t)i << 16, 32 << 10, 0);
  CHECK(ok, "client 1: 64 reads of 32 KB sent");
  if (a >= 0) close(a);
  int b = client();
  ok = b >= 0;
  for (uint32_t i = 0; ok && i < 16; i++) { uint32_t v = 0xc0000000u + i; ok = !tgc_post(b, CMD_MMIO_WRITE, 1, 0x8000 + 8 * i, &v, 4); }
  for (uint32_t i = 0; ok && i < 16; i++) ok = !tgc_send_req(b, CMD_MMIO_READ, 1, 0x8000 + 8 * i, 4, 0);
  int bad = 0;
  for (uint32_t i = 0; ok && i < 16; i++) {
    tg_resp_t r;
    uint32_t v = 0;
    size_t tl = 0;
    bad += tgc_take(b, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || tl != 4 || v != 0xc0000000u + i;
  }
  struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
  if (b >= 0) setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  char x;
  ssize_t extra = b >= 0 ? recv(b, &x, 1, 0) : 0;
  CHECK(ok && !bad && extra < 0, "client 2 gets its own 16 replies and nothing more (%d wrong, extra %zd)", bad, extra);
  if (b >= 0) close(b);
  CHECK(tgc_log_has(g_ilog, "bus master off"), "the clear between them landed");
  stop();
}
// a half-close with replies owed: every one of them still reaches the client
static void c_pipe_half_close(void) {
  if (start(NULL, NULL, NULL)) return;
  int fd = client();
  int ok = fd >= 0;
  for (uint32_t i = 0; ok && i < 32; i++) { uint32_t v = 0xd0000000u + i; ok = !tgc_post(fd, CMD_MMIO_WRITE, 1, 0x9000 + 8 * i, &v, 4); }
  for (uint32_t i = 0; ok && i < 32; i++) ok = !tgc_send_req(fd, CMD_MMIO_READ, 1, 0x9000 + 8 * i, 4, 0);
  if (ok) shutdown(fd, SHUT_WR);
  int bad = 0;
  for (uint32_t i = 0; ok && i < 32; i++) {
    tg_resp_t r;
    uint32_t v = 0;
    size_t tl = 0;
    bad += tgc_take(fd, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || v != 0xd0000000u + i;
  }
  char x;
  CHECK(ok && !bad && recv(fd, &x, 1, 0) == 0, "all 32 replies after the half-close, then end of file (%d wrong)", bad);
  if (fd >= 0) close(fd);
  stop();
}
// a client leaves with a lot owed: the drain reads all of it before the clear, whose replies are then its own
static void c_pipe_drain_clear(void) {
  if (start((const char *[]){BM_ON, NULL}, NULL, NULL)) return;
  int fd = client();
  int ok = cfg_read0(fd);
  for (int i = 0; ok && i < 96; i++) ok = !tgc_send_req(fd, CMD_MMIO_READ, 1, (uint64_t)i << 17, 128 << 10, 0);
  CHECK(ok, "96 reads of 128 KB sent, none taken");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "accepting the next client", 5000), "teardown done");
  int drained = line_of(g_ilog, "drain: ", 0), clear = line_of(g_ilog, "clear: PCI_COMMAND read", 0);
  CHECK(drained >= 0 && clear > drained && tgc_log_has(g_ilog, "every owed reply read and dropped"), "the owed replies drained before the clear (lines %d, %d)", drained, clear);
  CHECK(wait_bm_off(500), "bus master off (PCI_COMMAND %#x)", mock_cmd());
  CHECK(served_now(), "the next client is served");
  stop();
}

// One 17-byte reply header by recvmsg: 1 read whole with no descriptor, 0 a descriptor came with it (closed), -1
// end of file or an error. The tail, if any, is read by the caller.
static int take_hdr_nofd(int fd, tg_resp_t *r) {
  size_t got = 0;
  while (got < sizeof(*r)) {
    union { char b[CMSG_SPACE(4 * sizeof(int))]; struct cmsghdr align; } cb;
    struct iovec iov = {.iov_base = (char *)r + got, .iov_len = sizeof(*r) - got};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof(cb.b)};
    ssize_t k = recvmsg(fd, &m, 0);
    if (k <= 0) return -1;
    if (m.msg_controllen > 0 || (m.msg_flags & MSG_CTRUNC)) {
      for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_type == SCM_RIGHTS) for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) close(((int *)CMSG_DATA(c))[i]);
      return 0;
    }
    got += (size_t)k;
  }
  return 1;
}
// A pipelined client meets a fault on its 8th request, in the middle of 16 sent back to back, which the reply side
// takes in bursts (tg_take_ready): the client gets only right replies to requests before the fault, never a
// descriptor and nothing of the faulty reply, then is dropped. A fault the stream can be drained past: drain, clear and
// read-back run, and the next client gets only its own replies. One that loses the framing (wedges): WEDGED, the
// upstream kept open, the next client refused.
static void pipe_fault(const char *const menv[], uint8_t cmd, int wedges) {
  if (start(menv, (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  uint8_t buf[16 * sizeof(tg_req_t)];
  for (int i = 0; i < 16; i++) {
    tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = cmd == CMD_MMIO_READ ? 1 : 0, .arg0 = cmd == CMD_MMIO_READ ? 0x100u * (unsigned)i : 0, .arg1 = 4, .arg2 = 0};
    memcpy(buf + i * sizeof(q), &q, sizeof(q));
  }
  CHECK(fd >= 0 && !tg_send_all(fd, buf, sizeof(buf)), "16 requests sent in one write");
  int good = 0, bad = 0, fdseen = 0;
  for (int i = 0; fd >= 0 && i < 16; i++) {
    tg_resp_t r;
    int h = take_hdr_nofd(fd, &r);
    if (h < 0) break;
    if (h == 0) { fdseen++; break; }
    uint32_t v = 0;
    if (cmd == CMD_MMIO_READ && (r.status || tg_recv_all(fd, &v, 4))) { bad++; break; }
    if (r.status || (cmd == CMD_CFG_READ && r.resp0 != ID)) { bad++; break; }
    good++;
  }
  char x;
  ssize_t more = fd >= 0 ? recv(fd, &x, 1, 0) : 0;
  CHECK(!fdseen && !bad && good <= 7 && more <= 0, "only right replies to requests before the fault (%d), no descriptor (%d), nothing wrong (%d), then the end (%zd)",
        good, fdseen, bad, more);
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "replies taken in bursts", 3000) && !tgc_log_has(g_ilog, " 0 replies taken in bursts"), "the replies before the fault were taken in bursts");
  if (wedges) {
    CHECK(wait_log(g_ilog, "WEDGED", 3000) && refused_wedged() && alive(&g_ip) && !mock_session_ended(), "WEDGED: the next client refused, the upstream kept open");
    stop();
    return;
  }
  CHECK(wait_log(g_ilog, "accepting the next client", 6000) && wait_bm_off(500), "drain, clear and read-back ran (PCI_COMMAND %#x)", mock_cmd());
  int b = client(), ok = b >= 0;
  for (uint32_t i = 0; ok && i < 16; i++) { uint32_t v = 0xe0000000u + i; ok = !tgc_post(b, CMD_MMIO_WRITE, 1, 0xa000 + 8 * i, &v, 4); }
  for (uint32_t i = 0; ok && i < 16; i++) ok = !tgc_send_req(b, CMD_MMIO_READ, 1, 0xa000 + 8 * i, 4, 0);
  int wrong = 0;
  for (uint32_t i = 0; ok && i < 16; i++) {
    tg_resp_t r;
    uint32_t v = 0;
    size_t tl = 0;
    wrong += tgc_take(b, CMD_MMIO_READ, 4, &r, &v, 4, &tl) != 0 || tl != 4 || v != 0xe0000000u + i;
  }
  CHECK(ok && !wrong, "the next client gets only its own 16 replies (%d wrong)", wrong);
  if (b >= 0) close(b);
  CHECK(wait_count(g_ilog, "accepting the next client", 2, 3000), "and it is torn down as usual");
  stop();
}
static void c_pipe_fault_fd(void) { pipe_fault((const char *[]){BM_ON, "MOCK_TG_FAULT=fdcfg", "MOCK_TG_FAULT_AT=8", NULL}, CMD_CFG_READ, 0); }
static void c_pipe_fault_badstatus(void) { pipe_fault((const char *[]){BM_ON, "MOCK_TG_FAULT=badstatus", "MOCK_TG_FAULT_AT=8", NULL}, CMD_CFG_READ, 1); }
static void c_pipe_fault_mmiolen(void) { pipe_fault((const char *[]){BM_ON, "MOCK_TG_FAULT=mmiolen", "MOCK_TG_FAULT_AT=8", NULL}, CMD_MMIO_READ, 1); }
static void c_pipe_fault_stall(void) { pipe_fault((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=8", "MOCK_TG_FAULT_ARG=1200", NULL}, CMD_MMIO_READ, 0); }

// ===================== what a persistent session accumulates =====================

static int map_many(int n) {   // n MAP_SYSMEM_FDs of 16 KB on one client; how many succeeded
  int fd = client(), ok = 0;
  for (int i = 0; fd >= 0 && i < n; i++) {
    tg_resp_t r;
    int sfd = -1;
    if (tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 14, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) == 0 && sfd >= 0) ok++;
    if (sfd >= 0) close(sfd);
  }
  if (fd >= 0) close(fd);
  return ok;
}
static void c_dma_recycle(void) {
  if (start(NULL, NULL, NULL)) return;
  int a = map_many(100);
  CHECK(a == 100, "client 1: 100 DMA buffers (%d)", a);
  int b = map_many(100);
  CHECK(b == 100, "client 2: 100 more, past server.c's 128 per session (%d)", b);
  CHECK(wait_count(g_ilog, "accepting the next client", 2, 3000) && tgc_log_has(g_ilog, "recycling the upstream session"), "icudad recycled the session after each");
  int sessions = count_lines(g_mlog, "mock: client connected");
  CHECK(sessions == 3 && count_lines(g_mlog, "at session end (bus master off)") == 2, "a fresh server session after each, each ended with bus master off (%d sessions)", sessions);
  CHECK(served_now(), "a client without DMA");
  CHECK(wait_count(g_ilog, "accepting the next client", 3, 3000) && count_lines(g_mlog, "mock: client connected") == sessions, "keeps the session");
  stop();
}

// ===================== the session's first reply =====================

// server.c's refusal after a posted first write: logged as the refusal (the old icudad's `first` missed this case)
static void c_refused_after_write(void) {
  if (start((const char *[]){"MOCK_TG_NODRIVER=1", NULL}, NULL, NULL)) return;
  int fd = client();
  uint32_t v = 1;
  CHECK(fd >= 0 && !tgc_post(fd, CMD_MMIO_WRITE, 0, 0x100, &v, 4), "a posted write first");
  tg_resp_t r;
  char m[256];
  size_t tl;
  (void)tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, m, sizeof(m), &tl, NULL);
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "upstream refused the session", 2000), "icudad logged server.c's refusal");
  CHECK(!tgc_log_has(g_ilog, "out of contract"), "and not as a reply out of contract");
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 2000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 1, "the server ended the session: icudad exits 1 (status %#x)", st);
  stop();
}

// A refusal-shaped reply that cannot be server.c's (it comes after a reply on the same session: a recovered stall
// re-wrapped the connection, so the engine takes the next reply as a first one): the session is not known to be over,
// so icudad keeps the upstream open, WEDGED, instead of exiting
static void c_refusal_after_rewrap(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=600", "MOCK_TG_FAULT2=liarefuse", "MOCK_TG_FAULT2_AT=6", NULL},
            (const char *[]){WEDGE_FAST, NULL}, NULL)) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  CHECK(tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "the stalled request drops the client");
  close(fd);
  // the drain may finish in time or only on a WEDGED retry (timing): either way the connection is re-wrapped
  CHECK(wait_log(g_ilog, "re-wrapping the same connection", 4000) && wait_bm_off(500), "recovered from the stall, bus master off, re-wrapped");
  fd = client();
  char m[256];
  size_t tl = 0;
  (void)tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, m, sizeof(m), &tl, NULL);   // request 6: the lie
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "nothing shows that the server ended the session", 2000), "icudad does not take it for the server's refusal");
  usleep(300000);
  CHECK(alive(&g_ip) && !mock_session_ended(), "icudad alive, its upstream still open (WEDGED)");
  CHECK(refused_wedged(), "a new client is refused with a message");
  stop();
}

// ===================== --readonly =====================

static void c_readonly(void) {   // the read-only mode never writes, not even the clear
  if (start((const char *[]){BM_ON, NULL}, NULL, "--readonly")) return;
  int fd = client();
  CHECK(cfg_read0(fd), "a read through icudad --readonly");
  close(fd);
  usleep(300000);
  CHECK(served_now(), "the next client is served");
  usleep(100000);
  CHECK(!tgc_log_has(g_mlog, "mock: req cmd=4 "), "no CFG_WRITE ever reached the mock");
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: exits 0 (status %#x)", st);
  stop();
}

// --readonly with a latched stream (a reply stalled past the deadline, then drained): no clear is asked for (it would
// be a write, and no DMA can be mapped in this mode), so it re-wraps and serves on; a stop still exits 0
static void c_readonly_latched(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=1500", NULL}, (const char *[]){"ICUDAD_UP_TIMEOUT_MS=500", NULL}, "--readonly")) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  CHECK(tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "the stalled request drops the client");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "re-wrapping the same connection", 5000), "drained and re-wrapped");
  CHECK(served_now(), "the next client is served");
  CHECK(!tgc_log_has(g_mlog, "mock: req cmd=4 "), "no CFG_WRITE ever reached the mock");
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: exits 0 (status %#x)", st);
  stop();
}
// --readonly WEDGED (a reply that never comes): a stop exits 0, as an unwedged --readonly does
static void c_readonly_wedged_term(void) {
  if (start((const char *[]){BM_ON, "MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=0", NULL}, (const char *[]){WEDGE_FAST, NULL}, "--readonly")) return;
  int fd = client();
  CHECK(cfg_read0(fd), "first request answered");
  tg_resp_t r;
  CHECK(tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "the stalled request drops the client");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "WEDGED: attempt", 3000), "WEDGED, retrying the drain");
  kill(g_ip.pid, SIGTERM);
  int st = 0;
  CHECK(tgc_wait_exit(&g_ip, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0, "SIGTERM: exits 0 (status %#x)", st);
  CHECK(!tgc_log_has(g_mlog, "mock: req cmd=4 "), "no CFG_WRITE ever reached the mock");
  stop();
}

// After a recycle, another process is ahead of icudad in the server's queue (server.c serves one client at a time):
// the new session is logged as queued and unconfirmed, a client timed out on it is told why, and once the other
// process leaves, icudad's session is served and recovers
static void c_recycle_queued(void) {
  if (start(NULL, (const char *[]){"ICUDAD_UP_TIMEOUT_MS=500", NULL}, NULL)) return;
  int fd = client(), sfd = -1;
  tg_resp_t r;
  CHECK(fd >= 0 && tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 14, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) == 0 && sfd >= 0, "a DMA buffer mapped");
  if (sfd >= 0) close(sfd);
  int other = tgc_connect_wait(g_sock, 2000);   // another process, queued behind icudad's session
  CHECK(other >= 0, "another process connected to the server");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "queued, unconfirmed", 3000), "the new session is logged as queued and unconfirmed");
  CHECK(!tgc_log_has(g_ilog, "connected in"), "and not as connected");
  int c = client();
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) < 0, "a client on it times out");
  if (c >= 0) close(c);
  CHECK(wait_log(g_ilog, "probably serving another process", 1000), "the log says the server is probably serving another process");
  if (other >= 0) close(other);
  CHECK(wait_log(g_ilog, "re-wrapping the same connection", 6000), "icudad's session is served once the other leaves, and recovers");
  CHECK(served_now(), "the next client is served");
  stop();
}

// ICUDAD_STATS=1 (the statistics line, icudad.c THE STATISTICS): known traffic gives exact counts by command, sync and
// posted, with their bytes; every upstream reply is timed and nothing else (an unknown command, answered by icudad, is
// neither counted nor timed); ICUDAD_STATS_MS adds interval lines. stats_off: no line at all without it.
static int stats_traffic(int fd) {
  uint32_t v = 0x5a5a0000u;
  int ok = fd >= 0;
  for (int i = 0; ok && i < 5; i++) ok = !tgc_post(fd, CMD_MMIO_WRITE, 1, 0x2000 + 4 * (uint64_t)i, &v, 4);
  static uint8_t bulk[4096];   // over TG_BATCH_MAX: icudad sends it on its own (tg_mmio_write)
  ok = ok && !tgc_post(fd, CMD_MMIO_WRITE, 1, 0x3000, bulk, sizeof(bulk));
  for (int i = 0; ok && i < 7; i++) {
    tg_resp_t r;
    uint32_t got = 0;
    ok = tgc_rpc(fd, CMD_MMIO_READ, 1, 0x2000 + 4 * (uint64_t)(i % 5), 4, 0, NULL, 0, &r, &got, 4, NULL, NULL) == 0 && got == v;
  }
  for (int i = 0; ok && i < 3; i++) ok = cfg_read0(fd);
  if (ok) {
    tg_resp_t r;
    char m[64];
    size_t tl = 0;
    ok = tgc_rpc(fd, 200, 0, 0, 0, 0, NULL, 0, &r, m, sizeof(m), &tl, NULL) == 1;   // answered by icudad, status 1
  }
  return ok;
}
static void c_stats(void) {
  if (start(NULL, (const char *[]){"ICUDAD_STATS=1", "ICUDAD_STATS_MS=50", NULL}, NULL)) return;
  int fd = client();
  int ok = stats_traffic(fd);
  CHECK(ok, "6 posted writes (5 of 4 B, one of 4096 B), 7 MMIO_READs, 3 CFG_READs and one unknown command, all answered right");
  usleep(200000);   // a few intervals
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "stats client 1, session", 3000), "the session's statistics line is printed when the client goes");
  CHECK(tgc_log_has(g_ilog, "stats client 1, session: 10 sync, 6 posted ["), "10 sync, 6 posted (the unknown command is not counted)");
  CHECK(tgc_log_has(g_ilog, "MMIO_READ 7 (28 B)") && tgc_log_has(g_ilog, "CFG_READ 3 (0 B)") &&
        tgc_log_has(g_ilog, "MMIO_WRITE 6 (4116 B)"), "counts and bytes by command");
  CHECK(tgc_log_has(g_ilog, "]; 10 replies timed; queue p50 "), "every upstream reply timed, and only those");
  CHECK(tgc_log_has(g_ilog, "; in icudad p50 ") && tgc_log_has(g_ilog, "; QoS: request side "), "the times and the threads' QoS");
  CHECK(count_lines(g_ilog, "stats client 1, ") >= 3, "interval lines with ICUDAD_STATS_MS (%d stats lines)", count_lines(g_ilog, "stats client 1, "));
  CHECK(tgc_log_has(g_ilog, "stats client 1, 0-"), "the first interval starts at the session's start");
  CHECK(wait_log(g_ilog, "accepting the next client", 3000) && served_now(), "the teardown and the next client as usual");
  stop();
}
static void c_stats_off(void) {
  if (start(NULL, NULL, NULL)) return;
  int fd = client();
  CHECK(stats_traffic(fd), "the same traffic, answered right");
  if (fd >= 0) close(fd);
  CHECK(wait_log(g_ilog, "accepting the next client", 3000), "the client's teardown");
  CHECK(!tgc_log_has(g_ilog, "stats"), "no statistics line without ICUDAD_STATS=1");
  stop();
}

// ===================== the run =====================

enum { RED, GREEN };
typedef struct { const char *name; void (*fn)(void); int old; const char *note; } tcase_t;
static const tcase_t CASES[] = {
  {"kill_mid_message", c_kill_mid_message, RED, "SIGKILL of the client mid-message"},
  {"clear_unconditional", c_clear_unconditional, RED, "the clear writes whatever bit 2 reads"},
  {"eof_owed", c_eof_owed, RED, "client EOF with replies owed"},
  {"drain_stall", c_drain_stall, RED, "an upstream stall during the drain, then recovery"},
  {"drain_forever", c_drain_forever, RED, "an upstream stall during the drain, for good"},
  {"drain_cut_write", c_drain_cut_write, RED, "a partly sent upstream message finished by the drain"},
  {"broken_wedges", c_broken_wedges, RED, "an upstream desync that cannot be drained"},
  {"clear_stall", c_clear_stall, RED, "an upstream stall during the clear, then recovery"},
  {"clear_stall_forever", c_clear_stall_forever, RED, "an upstream stall during the clear, for good"},
  {"verify_fails", c_verify_fails, RED, "a failed verify (the mock ignores the write)"},
  {"verify_recovers", c_verify_recovers, RED, "a failed verify, then a retry that lands"},
  {"stray_fd", c_stray_fd, RED, "the stray fd"},
  {"sigterm", c_sigterm, RED, "SIGTERM of icudad with a client"},
  {"sigint_mid_call", c_sigint_mid_call, RED, "SIGINT of icudad mid-call"},
  {"sigterm_idle", c_sigterm_idle, RED, "SIGTERM of icudad with no client"},
  {"sigpipe", c_sigpipe, GREEN, "phase 0 ignores SIGPIPE already"},
  {"dma_recycle", c_dma_recycle, RED, "server.c's 128 DMA buffers per session"},
  {"refused_after_write", c_refused_after_write, RED, "the `first` logging note"},
  {"refusal_after_rewrap", c_refusal_after_rewrap, RED, "only a dead peer may end icudad"},
  {"readonly", c_readonly, GREEN, "phase 0's --readonly never writes either"},
  {"readonly_latched", c_readonly_latched, RED, "--readonly with a latched, drained stream"},
  {"readonly_wedged_term", c_readonly_wedged_term, RED, "SIGTERM of a WEDGED --readonly"},
  {"sig_hup", c_sig_SIGHUP, RED, "SIGHUP with a client that turned bus mastering on"},
  {"sig_quit", c_sig_SIGQUIT, RED, "SIGQUIT, likewise"},
  {"sig_alrm", c_sig_SIGALRM, RED, "SIGALRM, likewise"},
  {"sig_usr1", c_sig_SIGUSR1, RED, "SIGUSR1, likewise"},
  {"sig_usr2", c_sig_SIGUSR2, RED, "SIGUSR2, likewise"},
  {"sig_xcpu", c_sig_SIGXCPU, RED, "SIGXCPU, likewise"},
  {"sig_xfsz", c_sig_SIGXFSZ, RED, "SIGXFSZ, likewise"},
  {"sig_vtalrm", c_sig_SIGVTALRM, RED, "SIGVTALRM, likewise"},
  {"sig_prof", c_sig_SIGPROF, RED, "SIGPROF, likewise"},
  {"sig_emt", c_sig_SIGEMT, RED, "SIGEMT, likewise"},
  {"sig_term", c_sig_SIGTERM, RED, "SIGTERM, likewise"},
  {"sig_int", c_sig_SIGINT, RED, "SIGINT, likewise"},
  {"sig_trap", c_sig_SIGTRAP, RED, "SIGTRAP sent by another process, likewise"},
  {"sig_sys", c_sig_SIGSYS, RED, "SIGSYS sent by another process, likewise"},
  {"hup_wedged", c_hup_wedged, RED, "SIGHUP while WEDGED"},
  {"term_wedged_backoff", c_term_wedged_backoff, RED, "SIGTERM while WEDGED in a long backoff"},
  {"pipe_order", c_pipe_order, GREEN, "phase 0 pipelines in order too"},
  {"pipe_eof_next", c_pipe_eof_next, RED, "a pipelined client leaves; the next gets only its own"},
  {"pipe_half_close", c_pipe_half_close, GREEN, "phase 0 answers after a half-close too"},
  {"pipe_drain_clear", c_pipe_drain_clear, RED, "a lot owed at the end: drained before the clear"},
  {"pipe_fault_fd", c_pipe_fault_fd, RED, "a descriptor on a CFG_READ reply mid-burst"},
  {"pipe_fault_badstatus", c_pipe_fault_badstatus, RED, "status 7 mid-burst"},
  {"pipe_fault_mmiolen", c_pipe_fault_mmiolen, RED, "a too-long MMIO_READ reply mid-burst"},
  {"pipe_fault_stall", c_pipe_fault_stall, RED, "a stalled reply mid-burst"},
  {"recycle_queued", c_recycle_queued, RED, "another process ahead of icudad after a recycle"},
  {"stats", c_stats, RED, "ICUDAD_STATS: counts by command, timed replies, intervals"},
  {"stats_off", c_stats_off, GREEN, "no statistics line by default (phase 0 has none either)"},
};
#define NCASES ((int)(sizeof(CASES) / sizeof(CASES[0])))
#define CASE_TIMEOUT_MS 20000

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
  int status = 0, done = 0;
  for (int waited = 0; waited < CASE_TIMEOUT_MS; waited += 10) {
    if (waitpid(pid, &status, WNOHANG) == pid) { done = 1; break; }
    usleep(10000);
  }
  if (!done) {
    kill(-pid, SIGKILL);
    waitpid(pid, &status, 0);
    printf("  FAIL %s: HUNG, killed after %d ms\n", t->name, CASE_TIMEOUT_MS);
  }
  kill(-pid, SIGKILL);   // anything the case left behind (its mock, its icudad)
  char b[64] = {0};
  ssize_t n = read(pp[0], b, sizeof(b) - 1);
  close(pp[0]);
  *nchecks = *nfails = 0;
  if (done && WIFSIGNALED(status)) printf("  FAIL %s: died by signal %d\n", t->name, WTERMSIG(status));
  if (n > 0 && sscanf(b, "%d %d", nchecks, nfails) == 2 && done && WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
  *nchecks += 1;
  *nfails += 1;
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: owntest BUILD_DIR [--old ICUDAD] [CASE...]\n"); return 2; }
  int nsel = 0;
  const char *sel[64];
  snprintf(g_mock, sizeof(g_mock), "%s/mock_tg", argv[1]);
  snprintf(g_icudad, sizeof(g_icudad), "%s/icudad", argv[1]);
  for (int i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--old") && i + 1 < argc) { g_old = 1; snprintf(g_icudad, sizeof(g_icudad), "%s", argv[++i]); }
    else if (nsel < 64) sel[nsel++] = argv[i];
  }
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);
  tgc_rcvtimeo_ms = 3000;   // a read that hangs fails its check instead of the case
  if (tgc_mkdtemp(g_dir, sizeof(g_dir))) { perror("mkdtemp"); return 1; }
  char fake[400];
  snprintf(fake, sizeof(fake), "%s/faketmp/", g_dir);   // never the real ${TMPDIR}: any guard computes this one
  mkdir(fake, 0700);
  setenv("TMPDIR", fake, 1);
  printf("owntest (%s): working in %s\n", g_icudad, g_dir);
  int total = 0, failed = 0, bad = 0;
  for (int i = 0; i < NCASES; i++) {
    const tcase_t *t = &CASES[i];
    int pick = !nsel;
    for (int k = 0; k < nsel; k++) pick |= !strcmp(sel[k], t->name);
    if (!pick) continue;
    printf("%s\n", t->name);
    int nc = 0, nf = 0;
    run_case(t, &nc, &nf);
    total += nc;
    failed += nf;
    if (g_old) {
      int as_expected = t->old == RED ? nf > 0 : nf == 0;
      printf("  -> %s on the old icudad: %d of %d checks failed; expected %s (%s)%s\n", nf ? "RED" : "green", nf, nc, t->old == RED ? "RED" : "green",
             t->note, as_expected ? "" : "  <-- NOT AS EXPECTED");
      bad += !as_expected;
    }
  }
  if (g_old) {
    printf("owntest --old: %d checks run, %d failed; %d case(s) not as expected (logs in %s)\n", total, failed, bad, g_dir);
    return bad || !total ? 1 : 0;
  }
  printf("owntest: %d checks run, %d failed (logs in %s)\n", total, failed, g_dir);
  return failed || !total ? 1 : 0;
}
