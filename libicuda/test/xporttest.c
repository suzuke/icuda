// xporttest: libicuda's transport (include/icuda_pci.h) under fault injection, against mock/mock_tg (MOCK_TG_FAULT)
// and against a peer this test plays itself on a socket of its own, so what reached the "server" is counted byte for
// byte rather than inferred from a log. Covers the test gaps of docs/audit/A-B-transport-teardown.md that apply to the
// transport, teardown and loss files; each case names its gap.
//
// Two clients, one case list, as test/conntest.c does:
//   NEW  libicuda (the default build, `xporttest BUILD_DIR`);
//   OLD  macuda 523fe40's cuda-shim/libtinynv/src/pci_tinygpu.c and err.c, compiled from a scratch copy into
//        xporttest-old (`make test-xport-red`). macuda's handler and atexit teardown live in tinynv.c, which links the
//        whole driver, so OLD models them as the audit's probe did: the handler calls quiesce on the session and exits
//        (quiesce_and_continue with no exec), the teardown is an atexit quiesce with no owner check (put_the_card_down).
// Each case says what it expects on OLD: RED (fails there: the test bites), GREEN (already right there), NEW (no OLD
// counterpart; skipped). `xporttest-old BUILD_DIR --old` passes only when every RED case fails and every GREEN passes.
// Each case runs in its own forked child with its own mock or peer, under a watchdog. Nothing names the real server's
// socket: TMPDIR is a fresh fake directory, every socket is in a fresh /tmp directory.
//   usage: xporttest BUILD_DIR [--old] [CASE...]
#include "../../common/tg.h"
#include "../../common/tgc.h"
#ifdef XPORT_OLD
#include "tinynv_pci.h"
#else
#include "../include/icuda_lost.h"
#include "../include/icuda_pci.h"
#include "../include/icuda_replay.h"
#include "../src/exe_path.h"
#include "../src/internal.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef XPORT_OLD
// Linked only into xporttest's null backend. All mappings pass through unless a case arms one BAR failure.
static int g_fail_null_map;
void *icd_test_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  if (g_fail_null_map && --g_fail_null_map == 0) { errno = ENOMEM; return MAP_FAILED; }
  return mmap(addr, len, prot, flags, fd, off);
}
#endif

static int checks, fails;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static char g_dir[256], g_mock[600];
static int g_old;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static uint64_t ms_since(uint64_t t0) { return (now_ns() - t0) / 1000000ull; }
static void sleep_ms(int ms) { struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L}; while (nanosleep(&t, &t) && errno == EINTR) {} }
static int open_fds(void) { int n = 0; for (int i = 0; i < 1024; i++) n += fcntl(i, F_GETFD) != -1; return n; }
static uint8_t pat(uint64_t i) { return (uint8_t)(i * 7 + 3); }

// ================= the client adapter =================
typedef struct {
  const char *name;
  int (*open)(const char *path);
  void (*close)(void);
  int (*cfg_rd)(uint32_t off, uint32_t size, uint32_t *v);   // 0 ok, else failed
  int (*cfg_wr)(uint32_t off, uint32_t size, uint32_t v);    // 0 ok, 1 refused, <0 failed
  int (*win)(int slot, int bar, uint64_t off, uint64_t size);
  int (*rd)(int slot, uint64_t off, void *dst, size_t n);
  int (*wr)(int slot, uint64_t off, const void *src, size_t n);
  int (*issue)(int slot, uint64_t off, int tok);
  int (*take)(int slot, int tok, uint32_t *v);
  int (*dma)(size_t size, size_t *got, size_t *npages);
  int (*lost)(void);
  int (*quiesce)(void);
  int (*crash_install)(void);
  int (*teardown)(void);   // the atexit teardown: a quiesce
} client_t;
static const client_t *C;

#ifdef XPORT_OLD
static tinynv_pci_t PC;
static tinynv_mmio_t MW[4];
static int o_open(const char *path) { return tinynv_pci_open_tinygpu(path, &PC); }
static void o_close(void) { if (PC.close) PC.close(&PC); }
static int o_cfg_rd(uint32_t off, uint32_t size, uint32_t *v) { *v = PC.cfg_read(&PC, off, size); return *v == 0xffffffffu ? -1 : 0; }
static int o_cfg_wr(uint32_t off, uint32_t size, uint32_t v) { PC.cfg_write(&PC, off, size, v); return 0; }   // void: nothing to see
static int o_win(int s, int bar, uint64_t off, uint64_t size) { return PC.bar_map(&PC, bar, off, size, &MW[s]); }
static int o_rd(int s, uint64_t off, void *dst, size_t n) { nv_rd_block(&MW[s], off, dst, n); return 0; }
static int o_wr(int s, uint64_t off, const void *src, size_t n) { nv_wr_block(&MW[s], off, src, n); return 0; }
static int o_issue(int s, uint64_t off, int tok) { (void)tok; nv_rd32_send(&MW[s], off); return 0; }
static int o_take(int s, int tok, uint32_t *v) { (void)tok; *v = nv_rd32_recv(&MW[s]); return 0; }
static int o_dma(size_t size, size_t *got, size_t *np) {
  tinynv_dma_t d;
  int rc = PC.dma_alloc(&PC, size, &d);
  if (!rc) { *got = d.size; *np = d.npages; }
  return rc;
}
static int o_lost(void) { return PC.transport_dead && PC.transport_dead(&PC); }
static int o_quiesce(void) { PC.quiesce(&PC); return 0; }
static void o_handler(int sig) { PC.quiesce(&PC); _exit(128 + sig); }   // quiesce_and_continue's shape (tinynv.c:302)
static int o_crash_install(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = o_handler;
  sigemptyset(&sa.sa_mask);   // as catch_the_ways_out (tinynv.c:315-320)
  int sigs[] = {SIGABRT, SIGSEGV, SIGBUS, SIGINT, SIGTERM};
  for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, NULL);
  return 5;
}
static void o_atexit(void) { PC.quiesce(&PC); }   // put_the_card_down: no owner check (tinynv.c:145)
static int o_teardown(void) { return atexit(o_atexit); }
static const client_t OLD = {"OLD", o_open, o_close, o_cfg_rd, o_cfg_wr, o_win, o_rd, o_wr, o_issue, o_take, o_dma, o_lost, o_quiesce, o_crash_install, o_teardown};
#else
static icd_dev_t *D;
static icd_bar_t W[4];
static icd_tok_t TK[8];
static uint32_t g_timeout = 2000;
static int n_open(const char *path) { int rc = icd_open_tinygpu(path, &D); if (!rc) icd_set_timeout(D, g_timeout); return rc; }
static void n_close(void) { icd_close(D); D = NULL; }
static int n_cfg_rd(uint32_t off, uint32_t size, uint32_t *v) { return icd_cfg_rd(D, off, size, v); }
static int n_cfg_wr(uint32_t off, uint32_t size, uint32_t v) { return icd_cfg_wr(D, off, size, v); }
static int n_win(int s, int bar, uint64_t off, uint64_t size) { return icd_bar_open(D, bar, off, size, &W[s]); }
static int n_rd(int s, uint64_t off, void *dst, size_t n) { return icd_rd(&W[s], off, dst, n); }
static int n_wr(int s, uint64_t off, const void *src, size_t n) { return icd_wr(&W[s], off, src, n); }
static int n_issue(int s, uint64_t off, int tok) { return icd_rd_issue(&W[s], off, 4, &TK[tok]); }
static int n_take(int s, int tok, uint32_t *v) { return icd_rd_take(&W[s], &TK[tok], v, 4); }
static int n_dma(size_t size, size_t *got, size_t *np) {
  icd_dma_t d;
  int rc = icd_dma_alloc(D, size, &d);
  if (!rc) { *got = d.size; *np = d.npages; icd_dma_free(D, &d); }
  return rc;
}
static int n_lost(void) { return icd_state(D, NULL, 0) != ICD_ST_OK; }
static int n_quiesce(void) { return icd_quiesce(D); }
static int n_crash_install(void) { return icd_crash_install(); }
static void n_td(void *a) { (void)a; icd_quiesce(D); }
static int n_teardown(void) { return icd_atexit_teardown(D, n_td, NULL); }
static const client_t NEW = {"NEW", n_open, n_close, n_cfg_rd, n_cfg_wr, n_win, n_rd, n_wr, n_issue, n_take, n_dma, n_lost, n_quiesce, n_crash_install, n_teardown};
#endif

// ================= the mock =================
static tgc_proc_t g_mp;
static char g_sock[400], g_mlog[400];
static int start_mock(const char *const env[]) {
  snprintf(g_sock, sizeof(g_sock), "%s/m%d.sock", g_dir, (int)getpid());
  snprintf(g_mlog, sizeof(g_mlog), "%s/m%d.log", g_dir, (int)getpid());
  setenv("MOCK_TG_TRACE", "1", 1);
  for (int i = 0; env && env[i]; i++) putenv((char *)env[i]);
  if (tgc_spawn(&g_mp, g_mlog, (char *[]){g_mock, "--listen", g_sock, NULL}) || tgc_wait_path(g_sock, 5000)) { CHECK(0, "the mock started"); return -1; }
  return 0;
}
static int mock_count(const char *needle) {
  sleep_ms(30);
  FILE *f = fopen(g_mlog, "r");
  if (!f) return 0;
  char line[1024];
  int n = 0;
  while (fgets(line, sizeof(line), f)) n += strstr(line, needle) != NULL;
  fclose(f);
  return n;
}
static int start_open(const char *const env[]) {
  if (start_mock(env)) return -1;
  int rc = C->open(g_sock);
  CHECK(rc == 0, "the client opened the mock's socket");
  return rc;
}

// ================= the peer: a stand-in server inside this test, every byte counted =================
enum { P_NORMAL, P_HOLD_READ, P_HOLD_CFG, P_SLOW_WRITE, P_CFGW_ERR, P_DELAY_CFG, P_ABSENT, P_WINDOW, P_CARD, P_SEGS33, P_UNTERM,
       P_UNALIGNED, P_GO };
typedef struct {
  char path[300];
  int lis, fd, mode;
  long arg;
  pid_t victim;
  int sig;
  pthread_t th;
  _Atomic uint64_t rx, rx_mark, pay_ok, pay_bad, t_eof, t_mark;
  _Atomic int marked, eof, nreq, ncfgw, nreq_mark;
  _Atomic uint64_t pay_total;   // P_GO: payload bytes read, counted in bulk
  int go_fd;                    // P_GO: the write end of the client's go pipe
  _Atomic uint32_t pcicmd;
} peer_t;
static peer_t PEER;
static void peer_trigger(void) {
  atomic_store(&PEER.rx_mark, atomic_load(&PEER.rx));
  atomic_store(&PEER.t_mark, now_ns());
  atomic_store(&PEER.marked, 1);
  if (PEER.victim > 0 && PEER.sig) kill(PEER.victim, PEER.sig);
}
static size_t prd(void *b, size_t n) {
  size_t o = 0;
  while (o < n) {
    ssize_t k = recv(PEER.fd, (char *)b + o, n - o, 0);
    if (k > 0) { o += (size_t)k; atomic_fetch_add(&PEER.rx, (uint64_t)k); continue; }
    if (k < 0 && errno == EINTR) continue;
    break;
  }
  return o;
}
static void preply(uint8_t st, uint64_t r0, uint64_t r1) { tg_resp_t r = {st, r0, r1}; tg_send_all(PEER.fd, &r, sizeof(r)); }
static void preply_fd(uint64_t r0, uint64_t r1, int fd) {
  tg_resp_t r = {0, r0, r1};
  char cb[CMSG_SPACE(sizeof(int))];
  memset(cb, 0, sizeof(cb));
  struct iovec iov = {&r, sizeof(r)};
  struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof(cb)};
  struct cmsghdr *c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd, sizeof(int));
  (void)!sendmsg(PEER.fd, &m, 0);
}
static void peer_dma(uint64_t size) {
  uint64_t sz = tg_sysmem_size(size);
  char name[64];
  snprintf(name, sizeof(name), "/icuda_xt_%d_%ld", (int)getpid(), (long)atomic_load(&PEER.nreq));
  shm_unlink(name);
  int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  shm_unlink(name);
  if (fd < 0 || ftruncate(fd, (off_t)sz)) { preply(1, 0, 0); if (fd >= 0) close(fd); return; }
  uint64_t *t = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (t == MAP_FAILED) { preply(1, 0, 0); close(fd); return; }
  uint64_t base = 0x800000000ull, n = sz / 0x1000;
  if (PEER.mode == P_SEGS33) {   // one page per segment: 33+ segments, past what the dext describes
    for (uint64_t i = 0; i < n && 2 * i + 1 < sz / 8; i++) { t[2 * i] = base + i * 0x2000; t[2 * i + 1] = 0x1000; }
  } else if (PEER.mode == P_UNTERM) {   // one segment covering all, then no (0, 0): nonzero to the end of the mapping
    for (uint64_t i = 0; i < sz / 8; i++) t[i] = 0x1000;
    t[0] = base;
    t[1] = sz;
  } else if (PEER.mode == P_UNALIGNED) {
    t[0] = base + 0x10; t[1] = sz; t[2] = 0; t[3] = 0;
  } else { t[0] = base; t[1] = sz; t[2] = 0; t[3] = 0; }
  munmap(t, sz);
  preply_fd(sz, 0, fd);
  close(fd);
}
static void *peer_main(void *a) {
  (void)a;
  PEER.fd = accept(PEER.lis, NULL, NULL);
  if (PEER.fd < 0) return NULL;
  int hold = 0;
  static uint8_t buf[1 << 16];
  for (;;) {
    if (hold) {   // after the trigger: answer nothing, count every byte to the end
      if (prd(buf, sizeof(buf)) == 0) break;
      continue;
    }
    tg_req_t q;
    if (prd(&q, sizeof(q)) != sizeof(q)) break;
    atomic_fetch_add(&PEER.nreq, 1);
    uint32_t cmd = atomic_load(&PEER.pcicmd);
    switch (q.cmd) {
    case CMD_MAP_BAR: q.bar < 2 ? preply(0, 0x100000000ull * (q.bar + 1), q.bar ? 512u << 20 : 16u << 20) : preply(1, 0, 0); break;
    case CMD_CFG_READ: {
      if (PEER.mode == P_HOLD_CFG && !atomic_load(&PEER.marked) && q.arg0 == 0x40) { peer_trigger(); hold = 1; break; }
      if (PEER.mode == P_DELAY_CFG) sleep_ms((int)PEER.arg);
      uint64_t v = 0;
      if (q.arg0 == 0) v = PEER.mode == P_CARD ? (q.arg1 == 2 ? 0xffff : 0xffffffffu) : (q.arg1 == 2 ? 0x10de : 0x250410de);
      else if (q.arg0 == 4) v = PEER.mode == P_ABSENT || PEER.mode == P_CARD ? 0xffff : cmd & 0xffff;
      preply(0, v, 0);
      break;
    }
    case CMD_CFG_WRITE:
      atomic_fetch_add(&PEER.ncfgw, 1);
      if (PEER.mode == P_CFGW_ERR) { preply(1, 0, 0); break; }
      if (q.arg0 == 4 && q.arg1 == 2) atomic_store(&PEER.pcicmd, (uint32_t)q.arg2);
      preply(0, 0, 0);
      break;
    case CMD_MMIO_READ:
      if (PEER.mode == P_HOLD_READ && !atomic_load(&PEER.marked)) { peer_trigger(); hold = 1; break; }
      if (q.arg1 > sizeof(buf)) { preply(1, 0, 0); break; }
      for (uint64_t i = 0; i < q.arg1; i++) buf[i] = PEER.mode == P_WINDOW || PEER.mode == P_CARD ? 0xff : pat(q.arg0 + i);
      preply(0, q.arg1, 0);
      tg_send_all(PEER.fd, buf, q.arg1);
      break;
    case CMD_MMIO_WRITE:
      if (PEER.mode == P_GO) {   // full speed; at arg payload bytes, tell the client to raise its signal
        for (uint64_t got = 0; got < q.arg1;) {
          size_t k = q.arg1 - got < sizeof(buf) ? (size_t)(q.arg1 - got) : sizeof(buf);
          size_t r = prd(buf, k);
          uint64_t tot = atomic_fetch_add(&PEER.pay_total, r) + r;
          if (!atomic_load(&PEER.marked) && tot >= (uint64_t)PEER.arg) {
            atomic_store(&PEER.nreq_mark, atomic_load(&PEER.nreq));
            peer_trigger();
            (void)!write(PEER.go_fd, "g", 1);
            // read nothing for 30 ms: the writer fills the socket and waits, so the signal is delivered (microseconds)
            // before it could reach the next header; then read on (well inside the 100 ms an old handler waited)
            sleep_ms(30);
          }
          if (r < k) goto out;
          got += k;
        }
        break;
      }
      for (uint64_t got = 0; got < q.arg1;) {
        size_t k = q.arg1 - got < 65536 ? (size_t)(q.arg1 - got) : 65536;
        size_t r = prd(buf, k);
        for (size_t i = 0; i < r; i++) { if (buf[i] == pat(got + i)) atomic_fetch_add(&PEER.pay_ok, 1); else atomic_fetch_add(&PEER.pay_bad, 1); }
        if (r < k) goto out;
        got += k;
        if (PEER.mode == P_SLOW_WRITE) {
          sleep_ms(2);
          if (!atomic_load(&PEER.marked) && got >= (uint64_t)PEER.arg) peer_trigger();
        }
      }
      if (PEER.mode == P_SLOW_WRITE && atomic_load(&PEER.marked)) hold = 1;   // anything after the payload: counted
      break;
    case CMD_MAP_SYSMEM_FD: peer_dma(q.arg0); break;
    case CMD_RESET: preply(0, 0, 0); break;
    default: preply(1, 0, 0);
    }
  }
out:
  atomic_store(&PEER.t_eof, now_ns());
  atomic_store(&PEER.eof, 1);
  return NULL;
}
static int peer_start(int mode, long arg) {
  memset(&PEER, 0, sizeof(PEER));
  PEER.mode = mode;
  PEER.arg = arg;
  atomic_store(&PEER.pcicmd, 0x0406);   // memory decode and bus mastering on
  snprintf(PEER.path, sizeof(PEER.path), "%s/p%d.sock", g_dir, (int)getpid());
  PEER.lis = tg_listen(PEER.path, 1);
  if (PEER.lis < 0 || pthread_create(&PEER.th, NULL, peer_main, NULL)) { CHECK(0, "the peer started"); return -1; }
  pthread_detach(PEER.th);   // it ends with the session, or with the case's process
  return 0;
}
static int peer_wait_eof(int ms) { for (int i = 0; i < ms && !atomic_load(&PEER.eof); i += 5) sleep_ms(5); return atomic_load(&PEER.eof); }
static uint64_t peer_after(void) { return atomic_load(&PEER.rx) - atomic_load(&PEER.rx_mark); }

// ================= a client in a process of its own (its exit must not end the case) =================
typedef struct { int rc[8]; uint64_t t[4]; } result_t;
static result_t RES;
static int g_resfd = -1;
static void res_put(void) { if (g_resfd >= 0) (void)!write(g_resfd, &RES, sizeof(RES)); }
// fork the client; fn runs in it with stderr to `log`; returns its wait status (or -1 after killing a hang)
static int run_client(void (*fn)(void), const char *log, int ms, result_t *out) {
  int pp[2];
  if (pipe(pp)) return -1;
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    close(pp[0]);
    g_resfd = pp[1];
    memset(&RES, 0, sizeof(RES));
    int lf = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (lf >= 0) { dup2(lf, 2); close(lf); }
    fn();
    res_put();
    _exit(0);
  }
  close(pp[1]);
  PEER.victim = pid;
  int st = 0, done = 0;
  for (int w = 0; w < ms; w += 5) { if (waitpid(pid, &st, WNOHANG) == pid) { done = 1; break; } sleep_ms(5); }
  if (!done) { kill(pid, SIGKILL); waitpid(pid, &st, 0); st = -1; }
  memset(out, 0, sizeof(*out));
  ssize_t n = read(pp[0], out, sizeof(*out));
  (void)n;
  close(pp[0]);
  return st;
}
static int file_has(const char *path, const char *needle) { return tgc_log_has(path, needle); }
static int exited(int st, int code) { return st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == code; }

// ================= gaps 5-11, 20, 21, 4: the wire, NEW and OLD =================
// gap 5 recvmsg_eintr_or_short: every reply header in two sends 2 ms apart (5 bytes with the descriptor, then 12)
static void c_dma_split(void) {
  if (start_open((const char *[]){"MOCK_TG_SPLIT=1", NULL})) return;
  int before = open_fds();
  size_t got = 0, np = 0;
  int rc = C->dma(64 << 10, &got, &np);
  CHECK(rc == 0 && got == (64 << 10) && np == 16, "a DMA reply in two pieces is read whole (rc %d, %zu bytes, %zu pages)", rc, got, np);
  CHECK(!C->lost(), "and nothing latched");
  CHECK(open_fds() <= before, "no descriptor left behind (%d -> %d)", before, open_fds());
}
static volatile sig_atomic_t g_sigs;
static void on_usr1(int s) { (void)s; g_sigs++; }
static pthread_t g_main;
static _Atomic int g_pester;
static void *pester(void *a) { (void)a; while (atomic_load(&g_pester)) { pthread_kill(g_main, SIGUSR1); usleep(700); } return NULL; }
static pthread_t start_pester(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_usr1;   // no SA_RESTART: every blocking call it lands in returns EINTR
  sigaction(SIGUSR1, &sa, NULL);
  g_main = pthread_self();
  atomic_store(&g_pester, 1);
  pthread_t t;
  pthread_create(&t, NULL, pester, NULL);
  return t;
}
static void stop_pester(pthread_t t) { atomic_store(&g_pester, 0); pthread_join(t, NULL); }
// gap 5 again: the same split DMA reply with signals landing in the receive
static void c_dma_eintr(void) {
  if (start_open((const char *[]){"MOCK_TG_SPLIT=1", NULL})) return;
  pthread_t t = start_pester();
  size_t got = 0, np = 0;
  int ok = 1;
  for (int i = 0; i < 8 && ok; i++) ok = C->dma(16 << 10, &got, &np) == 0 && np == 4;
  stop_pester(t);
  CHECK(ok && !C->lost(), "eight split DMA replies under a signal every 0.7 ms all arrive whole (%d signals)", (int)g_sigs);
  uint32_t v = 0;
  CHECK(C->cfg_rd(0, 2, &v) == 0 && v == 0x10de, "and the stream is in step after (%#x)", v);
}
// gap 6 long_error_message: an error reply with a 300-byte message, then one longer than TG_MAX_ERRMSG
static void long_error(const char *arg) {
  char e1[64];
  snprintf(e1, sizeof(e1), "MOCK_TG_FAULT_ARG=%s", arg);
  if (start_open((const char *[]){"MOCK_TG_FAULT=longerr", "MOCK_TG_FAULT_AT=2", e1, NULL})) return;
  uint32_t v = 0;
  CHECK(C->cfg_rd(0, 2, &v) == 0 && v == 0x10de, "the first read is fine");
  C->cfg_rd(4, 2, &v);   // the long error
  uint64_t t0 = now_ns();
  int rc = C->cfg_rd(0, 2, &v);
  CHECK(ms_since(t0) < 1500, "the next call returns at once (%llu ms)", (unsigned long long)ms_since(t0));
  CHECK((rc == 0 && v == 0x10de) || (rc != 0 && C->lost()), "and is either read in step or refused with the loss latched (rc %d, %#x, lost %d)", rc, v, C->lost());
}
static void c_long_error_300(void) { long_error("300"); }
static void c_long_error_5000(void) { long_error("5000"); }
// gap 7 mmio_read_len_mismatch: status 0 with resp0 = arg1 + 4, and that many bytes
static void c_mmio_len(void) {
  if (start_open((const char *[]){"MOCK_TG_FAULT=mmiolen", "MOCK_TG_FAULT_AT=3", NULL})) return;
  CHECK(C->win(0, 0, 0, 0) == 0, "BAR0 opened");   // request 1
  uint32_t v = 0, w = 0;
  C->rd(0, 0x100, &w, 4);                          // request 2
  C->rd(0, 0x100, &w, 4);                          // request 3: 8 bytes come back
  int rc = C->cfg_rd(0, 2, &v);
  CHECK((rc == 0 && v == 0x10de) || (rc != 0 && C->lost()), "the reply after is read in step, or refused with the loss latched (rc %d, %#x)", rc, v);
}
// gap 8 server_wedged: the server takes a request and never answers
static void c_wedged(void) {
#ifndef XPORT_OLD
  g_timeout = 300;
#endif
  if (start_open((const char *[]){"MOCK_TG_FAULT=stall", "MOCK_TG_FAULT_ARG=0", "MOCK_TG_FAULT_AT=2", NULL})) return;
  uint32_t v = 0;
  C->cfg_rd(0, 2, &v);
  uint64_t t0 = now_ns();
  int rc = C->cfg_rd(4, 2, &v);
  uint64_t el = ms_since(t0);
  CHECK(rc != 0 && el >= 250 && el < 1200, "a call to a wedged server returns at its deadline, failed (rc %d, %llu ms)", rc, (unsigned long long)el);
  CHECK(C->lost(), "with the loss latched");
#ifndef XPORT_OLD
  char why[256];
  icd_state(D, why, sizeof(why));
  CHECK(strstr(why, "deadline") != NULL, "and its cause names the deadline: %s", why);
  t0 = now_ns();
  CHECK(C->cfg_rd(0, 2, &v) == ICD_ELOST && ms_since(t0) < 50, "every later call fails at once");
  // the mock sleeps through its stall and cannot see the session end; the peer can. The device stays open here, so
  // an end of stream comes from the latch's shutdown, not from a close (design decided 2: the owner sees it at once)
  if (peer_start(P_HOLD_CFG, 0)) return;
  icd_dev_t *d2;
  CHECK(icd_open_tinygpu(PEER.path, &d2) == ICD_OK, "opened the peer");
  icd_set_timeout(d2, 300);
  CHECK(icd_cfg_rd(d2, 0x40, 4, &v) == ICD_ELOST, "the held read latches LOST at its deadline");
  CHECK(peer_wait_eof(300) && peer_after() == 0, "and the session ends at the latch, with nothing more sent, while the device is still open");
  icd_close(d2);
#endif
}
// gap 9 bad_dma_replies, the ones the mock injects
static void bad_dma(const char *fault) {
  char e[64];
  snprintf(e, sizeof(e), "MOCK_TG_FAULT=%s", fault);
  if (start_open((const char *[]){e, NULL})) return;
  int before = open_fds();
  size_t got = 0, np = 0;
  int rc = C->dma(64 << 10, &got, &np);
  CHECK(rc != 0, "a %s DMA reply is refused (rc %d, %zu bytes)", fault, rc, got);
  CHECK(open_fds() <= before, "and leaves no descriptor behind (%d -> %d)", before, open_fds());
}
static void c_dma_nofd(void) { bad_dma("nofd"); }
static void c_dma_twofd(void) { bad_dma("twofd"); }
static void c_dma_fderr(void) { bad_dma("fderr"); }
static void c_dma_short(void) { bad_dma("dmasize"); }
// gap 9, the page list: more than 32 segments, a list with no terminator, a segment not on a page
static void peer_dma_case(int mode, size_t size, int want_ok) {
  if (peer_start(mode, 0)) return;
  CHECK(C->open(PEER.path) == 0, "opened the peer");
  size_t got = 0, np = 0;
  int rc = C->dma(size, &got, &np);
  if (want_ok) CHECK(rc == 0 && np == size / 4096, "a complete page list is taken, bounded (rc %d, %zu pages)", rc, np);
  else CHECK(rc != 0, "the page list is refused (rc %d, %zu pages)", rc, np);
}
static void c_dma_segs33(void) { peer_dma_case(P_SEGS33, 40 * 4096, 0); }
static void c_dma_unterm(void) { peer_dma_case(P_UNTERM, 2 << 20, 1); }
static void c_dma_unaligned(void) { peer_dma_case(P_UNALIGNED, 64 << 10, 0); }
// gap 10 mmio_write_over_64mb
static void c_write_64mb(void) {
  if (start_open((const char *[]){"MOCK_TG_BAR1_MB=80", NULL})) return;
  size_t n = (64u << 20) + 8192;
  uint8_t *src = malloc(n), *back = malloc(8192);
  for (size_t i = 0; i < n; i++) src[i] = pat(i);
  CHECK(C->win(1, 1, 0, 0) == 0, "BAR1 opened");
  C->wr(1, 0, src, n);
  int rc = C->rd(1, n - 8192, back, 8192);
  CHECK(mock_count("DANGER") == 0, "no message over server.c's 64 MB buffer reached the server");
  CHECK(rc == 0 && !memcmp(back, src + n - 8192, 8192), "and the bytes past 64 MB landed (rc %d)", rc);
  free(src);
  free(back);
}
// gap 11 window_bounds: past a window's end, and a window past its BAR
static void c_window_past(void) {
  if (start_open(NULL)) return;
  CHECK(C->win(0, 0, 0x1000, 0x1000) == 0, "a 4 KB window at 4 KB");
  int before = mock_count("mock: req ");
  uint32_t v = 0x12345678;
  int rc = C->wr(0, 0x1000, &v, 4);
  CHECK(mock_count("mock: req ") == before, "a write one past the window's end never reaches the server (rc %d)", rc);
  CHECK(C->lost(), "and it latches (a void call site cannot otherwise see it)");
}
static void c_window_wrap(void) {
  if (start_open(NULL)) return;
  int rc = C->win(0, 0, (16u << 20) + 0x1000, 0);
  CHECK(rc != 0, "a window starting past its BAR is refused (rc %d): macuda's bar_size - off wrapped and passed", rc);
}
// gap 20 cfg_write_error: a status-1 reply to CFG_WRITE reaches the caller
static void c_cfg_write_error(void) {
  if (peer_start(P_CFGW_ERR, 0)) return;
  CHECK(C->open(PEER.path) == 0, "opened the peer");
  int rc = C->cfg_wr(4, 2, 0x0402);
  CHECK(rc == 1, "the refusal reaches the caller (rc %d)", rc);
  uint32_t v = 0;
  CHECK(!C->lost() && C->cfg_rd(0, 2, &v) == 0 && v == 0x10de, "and the session goes on (%#x)", v);
}
// gap 21 split_read_two_windows
static void c_split_two(void) {
  if (start_open(NULL)) return;
  CHECK(C->win(0, 0, 0, 0x10000) == 0 && C->win(1, 0, 0x10000, 0x10000) == 0, "two windows on BAR0");
  uint32_t a = 0, b = 0, ta = 0, tb = 0;
  C->rd(0, 0x100, &a, 4);
  C->rd(1, 0x100, &b, 4);
  CHECK(a != b, "the two places differ (%#x, %#x)", a, b);
  C->issue(0, 0x100, 0);
  C->issue(1, 0x100, 1);
  C->take(0, 0, &ta);
  C->take(1, 1, &tb);
  CHECK(ta == a && tb == b, "each split read returns its own window's value (%#x %#x, want %#x %#x)", ta, tb, a, b);
}
// gap 21 split_read_plus_signal: the replies in pieces 20 ms apart, signals landing in every receive
static void c_split_signal(void) {
  if (start_open((const char *[]){"MOCK_TG_FAULT=split", "MOCK_TG_FAULT_AT=2", NULL})) return;
  CHECK(C->win(0, 0, 0, 0) == 0, "BAR0");
  uint32_t a = 0, b = 0, ta = 0, tb = 0;
  C->rd(0, 0x200, &a, 4);
  C->rd(0, 0x300, &b, 4);
  pthread_t t = start_pester();
  C->issue(0, 0x200, 0);
  C->issue(0, 0x300, 1);
  C->take(0, 0, &ta);
  C->take(0, 1, &tb);
  stop_pester(t);
  CHECK(ta == a && tb == b && !C->lost(), "split reads taken under a signal every 0.7 ms are right (%#x %#x, want %#x %#x; %d signals)", ta, tb, a, b, (int)g_sigs);
}
// gap 4 eintr_partial_send / eintr_partial_recv: a large write and read, the server slow, signals all through
static void c_eintr(void) {
  if (start_open((const char *[]){"MOCK_TG_FAULT=slowread", "MOCK_TG_FAULT_AT=2", "MOCK_TG_FAULT_ARG=65536", NULL})) return;
  size_t n = 4u << 20;
  uint8_t *src = malloc(n), *back = malloc(n);
  for (size_t i = 0; i < n; i++) src[i] = pat(i ^ 0x55);
  CHECK(C->win(1, 1, 0, 0) == 0, "BAR1");
  pthread_t t = start_pester();
  C->wr(1, 0, src, n);
  int rc = C->rd(1, 0, back, n);
  stop_pester(t);
  CHECK(rc == 0 && !memcmp(src, back, n) && !C->lost(), "4 MB written and read back whole under %d signals", (int)g_sigs);
  CHECK(mock_count("SHORT HEADER") == 0, "and no request header was split");
  free(src);
  free(back);
}
// quiesce on a function that is not there: a 2-byte read of all ones writes nothing (the analogue of gap 24 on TinyGPU)
static void c_quiesce_absent(void) {
  if (peer_start(P_ABSENT, 0)) return;
  CHECK(C->open(PEER.path) == 0, "opened the peer");
  C->quiesce();
  sleep_ms(50);
  CHECK(atomic_load(&PEER.ncfgw) == 0, "no config write after an all-ones PCI_COMMAND (%d)", atomic_load(&PEER.ncfgw));
}

// ================= gaps 1, 2, 3, 12, 13: the crash path, teardown and fork, NEW and OLD =================
static char g_clog[400];
static void cl_log(const char *tag) { snprintf(g_clog, sizeof(g_clog), "%s/c%d-%s.log", g_dir, (int)getpid(), tag); }
// gap 1 signal_during_round_trip: the client waits on an MMIO_READ reply; the peer sends the signal. Nothing more may
// reach the session (the probe's reentry: macuda's handler wrote PCI_COMMAND = 0 through it, then hung)
static int g_csig, g_cthread, g_closed_stdio;
static void *raise_later(void *a) { (void)a; sleep_ms(150); pthread_kill(g_main, 0); kill(getpid(), g_csig); return NULL; }
static void cl_round_trip(void) {
  if (g_closed_stdio) { close(0); close(1); close(2); }
  C->crash_install();
  if (C->open(PEER.path)) _exit(90);
  if (C->win(0, 0, 0, 0)) _exit(91);
  if (g_cthread) { g_main = pthread_self(); pthread_t t; pthread_create(&t, NULL, raise_later, NULL); }
  uint32_t v;
  C->rd(0, 0x40, &v, 4);   // held by the peer
  _exit(92);               // never: the signal ends the process inside the wait
}
static void round_trip(int sig, int on_thread, int no_stdio) {
  if (peer_start(P_HOLD_READ, 0)) return;
  g_csig = sig;
  g_cthread = on_thread;
  g_closed_stdio = no_stdio;
  PEER.sig = on_thread ? 0 : sig;   // on_thread: the client raises it on a thread of its own
  cl_log("rt");
  result_t r;
  int st = run_client(cl_round_trip, g_clog, 4000, &r);
  CHECK(exited(st, 128 + sig), "the client ended by the handler's _exit(%d) (status %#x)", 128 + sig, st);
  CHECK(atomic_load(&PEER.marked) && peer_wait_eof(1000), "the session ended with the process");
  CHECK(peer_after() == 0, "not one byte reached the session after the signal (%llu)", (unsigned long long)peer_after());
  CHECK(atomic_load(&PEER.ncfgw) == 0, "in particular no config write");
  if (!no_stdio && !g_old) CHECK(file_has(g_clog, "exiting without touching the GPU session"), "and its one line is on stderr");
}
static void c_sig_rt_term(void) { round_trip(SIGTERM, 0, 0); }
// AddressSanitizer keeps SIGSEGV and SIGBUS for itself, and icd_crash_install leaves a handler it finds in place
// (gap 15): built with it, the case sends SIGILL, a fault signal it leaves at its default
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FAULT_SIG SIGILL
#endif
#endif
#ifndef FAULT_SIG
#define FAULT_SIG SIGSEGV
#endif
static void c_sig_rt_segv(void) { round_trip(FAULT_SIG, 0, 0); }
static void c_sig_rt_thread(void) { round_trip(SIGABRT, 1, 0); }
static void c_sig_rt_nostdio(void) { round_trip(SIGTERM, 0, 1); }
// gap 2 signal_mid_payload: a 48 MB write, six times what the socket buffers hold (kern.ipc.maxsockbuf, 8 MB), so the
// client is still inside its send when the peer, reading 64 KB every 2 ms, signals it 256 KB in. The payload must
// arrive cut short, every byte of it the payload's, and nothing besides the two request headers.
#define MID_PAYLOAD (48u << 20)
static void cl_mid_payload(void) {
  C->crash_install();
  if (C->open(PEER.path) || C->win(1, 1, 0, 0)) _exit(90);
  size_t n = MID_PAYLOAD;
  uint8_t *src = malloc(n);
  for (size_t i = 0; i < n; i++) src[i] = pat(i);
  C->wr(1, 0, src, n);
  uint32_t v;
  C->cfg_rd(0, 2, &v);
  _exit(92);
}
static void c_sig_mid_payload(void) {
  if (peer_start(P_SLOW_WRITE, 256 << 10)) return;
  PEER.sig = SIGTERM;
  cl_log("mp");
  result_t r;
  int st = run_client(cl_mid_payload, g_clog, 5000, &r);
  CHECK(exited(st, 128 + SIGTERM), "the client ended by the handler (status %#x)", st);
  peer_wait_eof(1000);
  CHECK(atomic_load(&PEER.marked), "the signal landed mid-payload");
  CHECK(atomic_load(&PEER.pay_bad) == 0, "every payload byte that arrived is the payload's (%llu foreign of %llu)",
        (unsigned long long)atomic_load(&PEER.pay_bad), (unsigned long long)(atomic_load(&PEER.pay_ok) + atomic_load(&PEER.pay_bad)));
  uint64_t pay = atomic_load(&PEER.pay_ok) + atomic_load(&PEER.pay_bad), rx = atomic_load(&PEER.rx);
  int nreq = atomic_load(&PEER.nreq);
  CHECK(pay > (256u << 10) && pay < MID_PAYLOAD, "the payload was cut by the signal: %llu of %u bytes arrived", (unsigned long long)pay, MID_PAYLOAD);
  CHECK(nreq == 2 && rx == 2 * sizeof(tg_req_t) + pay, "nothing reached the session but the two headers and the payload (%d headers, %llu bytes beside the payload)",
        nreq, (unsigned long long)(rx - pay));
}
// The crash path stops a write running on ANOTHER thread (the verifier's repro): a 448 MB write, seven 64 MB messages,
// is under way on the main thread when the signal arrives on a different thread. From then on no new message header
// may reach the session: the chunk being sent may finish or be cut (icudad forwards only whole messages). stderr is a
// full pipe, so a handler that waited on it would let the write run on. The peer reads at full speed and, 72 MB in
// (mid second message), tells the client through a pipe to raise the signal, then reads nothing for 30 ms:
//   other    pthread_kill on an idle thread; the writer does not block SIGTERM
//   blocked  the writer blocks SIGTERM; kill() to the process, which only the idle thread can take
static int g_gopipe[2] = {-1, -1}, g_wvariant;
static pthread_t g_idle_th;
static void full_stderr(void) {
  int p[2];
  if (pipe(p)) _exit(89);
  fcntl(p[1], F_SETFL, O_NONBLOCK);
  char junk[4096];
  memset(junk, 'j', sizeof(junk));
  while (write(p[1], junk, sizeof(junk)) > 0) {}
  fcntl(p[1], F_SETFL, 0);   // blocking again, and full; the read end stays open, so it is full, not broken
  dup2(p[1], 2);
}
static void *idle_main(void *a) { (void)a; for (;;) pause(); return NULL; }
static void *killer_main(void *a) {
  (void)a;
  char b;
  while (read(g_gopipe[0], &b, 1) < 0 && errno == EINTR) {}
  if (g_wvariant == 0) pthread_kill(g_idle_th, SIGTERM);
  else kill(getpid(), SIGTERM);
  for (;;) pause();
  return NULL;
}
#define WRITER_TOTAL (448ull << 20)
static void cl_writer_sig(void) {
  full_stderr();
  C->crash_install();
  if (C->open(PEER.path) || C->win(1, 1, 0, 0)) _exit(90);
  uint8_t *src = calloc(1, WRITER_TOTAL);
  if (!src) _exit(91);
  sigset_t term;
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  pthread_t k;
  pthread_create(&g_idle_th, NULL, idle_main, NULL);   // SIGTERM open: the only thread that may take it
  pthread_sigmask(SIG_BLOCK, &term, NULL);
  pthread_create(&k, NULL, killer_main, NULL);         // inherits the block
  if (g_wvariant == 0) pthread_sigmask(SIG_UNBLOCK, &term, NULL);
  C->wr(1, 0, src, WRITER_TOTAL);
  _exit(92);   // never: the signal ends the process inside the write
}
static void writer_sig(int variant) {
  if (pipe(g_gopipe)) { CHECK(0, "pipe"); return; }
  if (peer_start(P_GO, 72 << 20)) return;
  PEER.go_fd = g_gopipe[1];
  g_wvariant = variant;
  cl_log(variant ? "wsb" : "wso");
  result_t r;
  int st = run_client(cl_writer_sig, g_clog, 8000, &r);
  CHECK(exited(st, 128 + SIGTERM), "the client ended by the handler's _exit(143) (status %#x)", st);
  peer_wait_eof(2000);
  int before = atomic_load(&PEER.nreq_mark), after = atomic_load(&PEER.nreq);
  uint64_t pay = atomic_load(&PEER.pay_total);
  printf("  %llu of %llu MB arrived; %d headers at the signal, %d at the end\n", (unsigned long long)(pay >> 20),
         (unsigned long long)(WRITER_TOTAL >> 20), before, after);
  CHECK(atomic_load(&PEER.marked), "the signal was raised mid-write (%llu MB in)", (unsigned long long)(pay >> 20));
  CHECK(after == before, "no new message header reached the session after the signal (%d headers at the signal, %d at the end)", before, after);
  CHECK(pay < WRITER_TOTAL, "and the write did not run to its end (%llu of %llu MB arrived)", (unsigned long long)(pay >> 20),
        (unsigned long long)(WRITER_TOTAL >> 20));
}
static void c_sig_writer_other(void) { writer_sig(0); }
static void c_sig_writer_blocked(void) { writer_sig(1); }

// The transport serialises its callers: eight threads at once, each its own places in BAR0 and BAR1, config reads,
// split reads and DMA buffers. Nothing latches and every value comes back as written.
#define NTHR 8
static _Atomic int g_bad, g_done;
static void *mixed_main(void *a) {
  int id = (int)(intptr_t)a;
  uint8_t blk[256], back[256];
  for (int i = 0; i < 200; i++) {
    uint32_t v = 0;
    if (C->cfg_rd(0, 2, &v) || v != 0x10de) atomic_fetch_add(&g_bad, 1);
    for (int k = 0; k < 256; k++) blk[k] = (uint8_t)(id * 31 + i * 7 + k);
    uint64_t at = (uint64_t)id * 0x10000 + (uint64_t)(i % 16) * 256;
    C->wr(1, at, blk, sizeof(blk));
    memset(back, 0, sizeof(back));
    if (C->rd(1, at, back, sizeof(back)) || memcmp(blk, back, sizeof(back))) atomic_fetch_add(&g_bad, 1);
    uint32_t w = 0xa5000000u | (uint32_t)(id << 16) | (uint32_t)i, t = 0;
    C->wr(0, (uint64_t)id * 0x1000, &w, 4);
    C->issue(0, (uint64_t)id * 0x1000, id);
    if (C->take(0, id, &t) || t != w) atomic_fetch_add(&g_bad, 1);
    if (i % 50 == 0) { size_t got = 0, np = 0; if (C->dma(4096 * (1 + id % 3), &got, &np)) atomic_fetch_add(&g_bad, 1); }
  }
  atomic_fetch_add(&g_done, 1);
  return NULL;
}
static void c_threads(void) {
  if (start_open(NULL)) return;
  CHECK(C->win(0, 0, 0, 0) == 0 && C->win(1, 1, 0, 0) == 0, "BAR0 and BAR1");
  pthread_t th[NTHR];
  for (int i = 0; i < NTHR; i++) pthread_create(&th[i], NULL, mixed_main, (void *)(intptr_t)i);
  for (int i = 0; i < NTHR; i++) pthread_join(th[i], NULL);
  CHECK(atomic_load(&g_done) == NTHR && atomic_load(&g_bad) == 0, "%d threads x 200 mixed calls: %d wrong or failed", NTHR, atomic_load(&g_bad));
  CHECK(!C->lost(), "and nothing latched");
}

// gap 3 teardown_vs_thread: atexit runs while another thread waits in a call. The teardown sends nothing beside it:
// on NEW its quiesce waits for the session lock until the held call misses its deadline (2 s here) and latches LOST,
// then finds the session lost and sends nothing. So exit() can wait as long as an op in flight's deadline.
static void *cl_waiter(void *a) { (void)a; uint32_t v; C->cfg_rd(0x40, 4, &v); return NULL; }
static void cl_teardown_thread(void) {
  if (C->open(PEER.path)) _exit(90);
  C->teardown();
  pthread_t t;
  pthread_create(&t, NULL, cl_waiter, NULL);
  for (int i = 0; i < 200 && !atomic_load(&PEER.marked); i++) sleep_ms(5);   // the peer holds the thread's read
  exit(0);   // atexit: the teardown's quiesce meets the thread inside the transport
}
static void c_teardown_thread(void) {
  if (peer_start(P_HOLD_CFG, 0)) return;
  cl_log("td");
  result_t r;
  int st = run_client(cl_teardown_thread, g_clog, 4000, &r);
  CHECK(exited(st, 0), "the client exited (status %#x)", st);
  peer_wait_eof(1000);
  CHECK(atomic_load(&PEER.marked), "a thread was inside a call at exit");
  CHECK(peer_after() == 0 && atomic_load(&PEER.ncfgw) == 0, "the teardown sent nothing beside it (%llu bytes)", (unsigned long long)peer_after());
}
// gap 12 fork_child_exit: a forked child of an open session uses it, then exits. Nothing from the child reaches it,
// the parent's session goes on, and a long-lived child does not keep it open after the parent closes it.
static void cl_fork(void) {
  if (C->open(PEER.path)) _exit(90);
  C->teardown();
  uint32_t v = 0;
  if (C->cfg_rd(0, 2, &v) || v != 0x10de) _exit(91);
  int before = atomic_load(&PEER.nreq);
  (void)before;
  pid_t c = fork();
  if (c == 0) {
    uint32_t w = 0;
    int rc = C->cfg_rd(0, 2, &w);   // refused in the child
    C->quiesce();                    // so is this
    exit(rc == 0 ? 3 : 0);           // and its atexit teardown runs nothing
  }
  int st;
  waitpid(c, &st, 0);
  RES.rc[0] = WIFEXITED(st) ? WEXITSTATUS(st) : 100;
  RES.rc[1] = C->cfg_rd(0, 2, &v) == 0 && v == 0x10de;   // the parent's session, intact
  // a long-lived child, then the parent closes: the session must end for its owner although the child lives
  pid_t lc = fork();
  if (lc == 0) { sleep_ms(3000); _exit(0); }
  RES.t[0] = now_ns();
  C->close();
  RES.t[1] = now_ns();
  res_put();
  sleep_ms(1500);   // the case looks for the end of the session while both processes live
  kill(lc, SIGKILL);
  waitpid(lc, NULL, 0);
  _exit(0);
}
static void c_fork_child(void) {
  if (peer_start(P_NORMAL, 0)) return;
  cl_log("fk");
  result_t r;
  // the case checks the peer while the client still sleeps, so run it in the background of this check
  pid_t pid;
  int pp[2];
  if (pipe(pp)) return;
  fflush(stdout);
  if ((pid = fork()) == 0) {
    close(pp[0]);
    g_resfd = pp[1];
    int lf = open(g_clog, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (lf >= 0) { dup2(lf, 2); close(lf); }
    cl_fork();
  }
  close(pp[1]);
  memset(&r, 0, sizeof(r));
  ssize_t n = read(pp[0], &r, sizeof(r));   // after the close
  CHECK(n == (ssize_t)sizeof(r), "the client reported");
  CHECK(r.rc[0] == 0, "in the child the session refused every call (child exit %d)", r.rc[0]);
  CHECK(r.rc[1] == 1, "the parent's session went on after the child exited");
  CHECK(atomic_load(&PEER.ncfgw) == 0, "nothing the child or its exit did reached the session (%d config writes)", atomic_load(&PEER.ncfgw));
  CHECK(atomic_load(&PEER.nreq) == 2, "exactly the parent's two requests arrived (%d)", atomic_load(&PEER.nreq));
  CHECK(peer_wait_eof(800), "the parent's close ended the session although a forked child still lives");
  kill(pid, SIGKILL);
  waitpid(pid, NULL, 0);
  close(pp[0]);
}
// gap 13 stderr_broken_pipe: fd 2 a pipe with no reader, SIGPIPE at its default, another thread with it unblocked.
// The server goes; the loss still latches and says it, and the process lives.
static void *idle(void *a) { (void)a; for (;;) pause(); return NULL; }
static void cl_broken_stderr(void) {
  int p[2];
  if (pipe(p)) _exit(90);
  close(p[0]);
  dup2(p[1], 2);
  close(p[1]);
  signal(SIGPIPE, SIG_DFL);
  pthread_t t;
  pthread_create(&t, NULL, idle, NULL);
  if (C->open(g_sock)) _exit(91);
  uint32_t v;
  if (C->cfg_rd(0, 2, &v)) _exit(92);
  kill(getppid(), SIGUSR2);   // "stop the server now"
  sleep_ms(300);
  int rc = C->cfg_rd(0, 2, &v);
  RES.rc[0] = rc != 0;
  RES.rc[1] = C->lost();
  res_put();
  _exit(0);
}
static volatile sig_atomic_t g_go;
static void on_usr2(int s) { (void)s; g_go = 1; }
static void c_broken_stderr(void) {
  if (start_mock(NULL)) return;
  signal(SIGUSR2, on_usr2);
  cl_log("bp");
  result_t r;
  int pp[2];
  if (pipe(pp)) return;
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) { close(pp[0]); g_resfd = pp[1]; cl_broken_stderr(); }
  close(pp[1]);
  for (int i = 0; i < 400 && !g_go; i++) sleep_ms(5);
  tgc_stop(&g_mp);   // the server goes
  int st = 0, done = 0;
  for (int w = 0; w < 4000; w += 5) { if (waitpid(pid, &st, WNOHANG) == pid) { done = 1; break; } sleep_ms(5); }
  if (!done) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
  memset(&r, 0, sizeof(r));
  ssize_t n = read(pp[0], &r, sizeof(r));
  close(pp[0]);
  CHECK(done && WIFEXITED(st) && WEXITSTATUS(st) == 0, "the client lived through logging the loss to a broken stderr (status %#x%s)", st,
        done && WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE ? ": killed by SIGPIPE" : "");
  CHECK(n == (ssize_t)sizeof(r) && r.rc[0] && r.rc[1], "the call failed and the loss latched");
}

#ifndef XPORT_OLD
// ================= NEW only =================
// gap 13, the handler's half: a broken stderr does not change how the crash path ends
static void cl_broken_stderr_sig(void) {
  int p[2];
  if (pipe(p)) _exit(90);
  close(p[0]);
  dup2(p[1], 2);
  close(p[1]);
  signal(SIGPIPE, SIG_DFL);
  icd_crash_install();
  kill(getpid(), SIGTERM);
  _exit(91);
}
static void c_broken_stderr_sig(void) {
  cl_log("bps");
  result_t r;
  int st = run_client(cl_broken_stderr_sig, g_clog, 3000, &r);
  CHECK(exited(st, 128 + SIGTERM), "the handler still exits 143 with stderr a broken pipe (status %#x)", st);
}
// gap 14 rescue_latency, restated: there is no in-process rescue; what must not wait on logging is the disconnect that
// lets the owner (icudad) clear bus mastering. stderr is a full pipe nobody reads: the session ends before the log
// attempt, which gives up after 100 ms, and the call returns within its deadline plus that.
static void cl_full_stderr(void) {
  int p[2];
  if (pipe(p)) _exit(90);
  fcntl(p[1], F_SETFL, O_NONBLOCK);
  char junk[4096];
  memset(junk, 'j', sizeof(junk));
  while (write(p[1], junk, sizeof(junk)) > 0) {}
  fcntl(p[1], F_SETFL, 0);   // blocking again, and full
  dup2(p[1], 2);
  if (icd_open_tinygpu(PEER.path, &D)) _exit(91);
  icd_set_timeout(D, 300);
  uint32_t v;
  RES.t[0] = now_ns();
  RES.rc[0] = icd_cfg_rd(D, 0x40, 4, &v);   // held: the deadline passes
  RES.t[1] = now_ns();
  res_put();
  _exit(0);
}
static void c_disconnect_first(void) {
  if (peer_start(P_HOLD_CFG, 0)) return;
  cl_log("fs");
  result_t r;
  int st = run_client(cl_full_stderr, g_clog, 4000, &r);
  CHECK(exited(st, 0), "the client did not hang on a full stderr (status %#x)", st);
  uint64_t el = (r.t[1] - r.t[0]) / 1000000u;
  CHECK(r.rc[0] == ICD_ELOST && el >= 280 && el < 900, "the call failed at its deadline plus the bounded log (%llu ms)", (unsigned long long)el);
  CHECK(peer_wait_eof(500), "the session ended");
  uint64_t teof = atomic_load(&PEER.t_eof);
  CHECK(teof && teof + 50000000ull < r.t[1], "it ended before the log attempt gave up: the disconnect comes first (eof %lld ms before return)",
        (long long)((int64_t)(r.t[1] - teof) / 1000000));
}
// gap 15 sig_ign_inherited
static void cl_sig_ign(void) {
  signal(SIGINT, SIG_IGN);
  icd_crash_install();
  struct sigaction sa;
  sigaction(SIGINT, NULL, &sa);
  RES.rc[0] = sa.sa_handler == SIG_IGN;
  sigaction(SIGTERM, NULL, &sa);
  RES.rc[1] = sa.sa_handler == icd_crash_handler;
  icd_dev_t *d;
  if (icd_open_null(0, &d)) _exit(91);
  raise(SIGINT);
  uint32_t v = 0;
  RES.rc[2] = icd_cfg_rd(d, 0, 2, &v) == ICD_OK && v == 0x10de && icd_state(d, NULL, 0) == ICD_ST_OK;
  res_put();
  _exit(0);
}
static void c_sig_ign(void) {
  cl_log("ign");
  result_t r;
  int st = run_client(cl_sig_ign, g_clog, 3000, &r);
  CHECK(exited(st, 0), "an ignored SIGINT stays ignored: the process carried on (status %#x)", st);
  CHECK(r.rc[0] && r.rc[1] && r.rc[2], "SIGINT still SIG_IGN %d, SIGTERM taken %d, the device untouched %d", r.rc[0], r.rc[1], r.rc[2]);
}
// gap 16 host_handler_returns: the host's SIGINT handler (no SA_RESTART) is left in place; it lands inside a call,
// returns, and the call completes in step, nothing extra sent
static volatile sig_atomic_t g_host;
static void host_int(int s) { (void)s; g_host++; }
static void *int_later(void *a) { (void)a; sleep_ms(100); pthread_kill(g_main, SIGINT); return NULL; }
static void cl_host_handler(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = host_int;
  sigaction(SIGINT, &sa, NULL);
  icd_crash_install();
  struct sigaction now;
  sigaction(SIGINT, NULL, &now);
  RES.rc[0] = now.sa_handler == host_int;
  if (icd_open_tinygpu(PEER.path, &D)) _exit(91);
  g_main = pthread_self();
  pthread_t t;
  pthread_create(&t, NULL, int_later, NULL);
  uint32_t v = 0;
  RES.rc[1] = icd_cfg_rd(D, 0, 2, &v) == ICD_OK && v == 0x10de;   // the peer answers after 300 ms
  pthread_join(t, NULL);
  RES.rc[2] = g_host;
  RES.rc[3] = icd_cfg_rd(D, 0, 4, &v) == ICD_OK && v == 0x250410de && icd_state(D, NULL, 0) == ICD_ST_OK;
  res_put();
  _exit(0);
}
static void c_host_handler(void) {
  if (peer_start(P_DELAY_CFG, 300)) return;
  cl_log("hh");
  result_t r;
  int st = run_client(cl_host_handler, g_clog, 4000, &r);
  CHECK(exited(st, 0), "the client carried on (status %#x)", st);
  CHECK(r.rc[0], "the host's SIGINT handler was left in place");
  CHECK(r.rc[1] && r.rc[2] == 1 && r.rc[3], "it ran inside the call (%d), which completed in step, and so did the next", r.rc[2]);
  CHECK(atomic_load(&PEER.nreq) == 2, "exactly two requests reached the session (%d)", atomic_load(&PEER.nreq));
}
// the open path: the guard, TINYNV_SOCKET, the descriptor off 0-2
static void c_open_guard(void) {
  char real[400];
  snprintf(real, sizeof(real), "%stinygpu.sock", getenv("TMPDIR"));
  icd_dev_t *d = NULL;
  CHECK(icd_open_tinygpu(real, &d) != ICD_OK && !d, "the (fake) ${TMPDIR}tinygpu.sock is refused: %s", icd_last_error());
  CHECK(strstr(icd_last_error(), "real TinyGPU server") != NULL, "by the guard");
  unsetenv("TINYNV_SOCKET");
  CHECK(icd_open_tinygpu(NULL, &d) == ICD_EINVAL, "no TINYNV_SOCKET, no session");
  setenv("TINYNV_SOCKET", "", 1);
  CHECK(icd_open_tinygpu(NULL, &d) == ICD_EINVAL, "an empty TINYNV_SOCKET names nothing");
  if (start_mock(NULL)) return;
  setenv("TINYNV_SOCKET", g_sock, 1);
  int saved = dup(0), s1 = dup(1), s2 = dup(2);
  unsigned char was_sock[1024] = {0};   // the sockets this process already holds, the copies of stdio among them
  for (int i = 0; i < 1024; i++) { struct stat sb; was_sock[i] = !fstat(i, &sb) && S_ISSOCK(sb.st_mode); }
  close(0); close(1); close(2);
  int rc = icd_open_tinygpu(NULL, &d);
  int fd = -1, nsock = 0;   // the session: the one new socket (the mock is a process of its own)
  for (int i = 0; i < 1024; i++) { struct stat sb; if (!was_sock[i] && !fstat(i, &sb) && S_ISSOCK(sb.st_mode)) { fd = i; nsock++; } }
  dup2(saved, 0); dup2(s1, 1); dup2(s2, 2);
  close(saved); close(s1); close(s2);
  CHECK(rc == ICD_OK, "TINYNV_SOCKET opens the mock: %s", icd_last_error());
  CHECK(nsock == 1 && fd > 2 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "with stdio closed the session still sits above 2, close-on-exec (fd %d of %d sockets)", fd, nsock);
  uint32_t v = 0;
  CHECK(d && icd_cfg_rd(d, 0, 2, &v) == ICD_OK && v == 0x10de, "and works");
  icd_close(d);
  char dir[1024];
  CHECK(tinynv_exe_dir(dir, sizeof(dir)) == 0 && dir[0] == '/', "exe_path.h, kept: the executable's directory is %s", dir);
}
// the window rules on the mapped path and the RPC path alike (null device), the split read, barriers, sub-windows
static void null_windows(unsigned flags) {
  icd_dev_t *d;
  CHECK(icd_open_null(flags, &d) == ICD_OK, "the null device opened");
  icd_bar_t b0, sub;
  CHECK(icd_bar_open(d, 0, 0, 0, &b0) == ICD_OK && b0.size == (16u << 20), "BAR0, whole");
  CHECK(!!b0.ptr == !(flags & ICD_NULL_RPC), "a mapped window or an RPC window as asked");
  CHECK(icd_wr32(&b0, 0x100, 0xabcd1234) == ICD_OK, "a word written");
  uint32_t v = 0;
  CHECK(icd_rd32(&b0, 0x100, &v) == ICD_OK && v == 0xabcd1234, "and read back (%#x)", v);
  uint8_t blk[11], back[11];
  for (int i = 0; i < 11; i++) blk[i] = (uint8_t)(0x10 + i);
  CHECK(icd_wr(&b0, 0x200, blk, 11) == ICD_OK && icd_rd(&b0, 0x200, back, 11) == ICD_OK && !memcmp(blk, back, 11), "11 bytes: words, then a byte tail");
  CHECK(icd_bar_sub(&b0, 0x100, 0x100, &sub) == ICD_OK && icd_rd32(&sub, 0, &v) == ICD_OK && v == 0xabcd1234, "a sub-window sees the same word");
  CHECK(icd_bar_sub(&b0, 0x102, 4, &sub) == ICD_EINVAL, "a device sub-window off a word is refused");
  CHECK(icd_bar_sub(&b0, (16u << 20) - 4, 8, &sub) == ICD_EINVAL, "a sub-window past the end is refused");
  icd_tok_t t1, t2;
  CHECK(icd_rd_issue(&b0, 0x100, 4, &t1) == ICD_OK && icd_rd_issue(&b0, 0x200, 4, &t2) == ICD_OK, "two split reads issued");
  icd_wr32(&b0, 0x100, 0x55555555);   // after the issue: the issued value stands
  uint32_t a = 0, b = 0;
  CHECK(icd_rd_take(&b0, &t2, &b, 4) == ICD_OK && icd_rd_take(&b0, &t1, &a, 4) == ICD_OK, "taken out of order");
  CHECK(a == 0xabcd1234 && b == 0x13121110, "each its own value (%#x %#x)", a, b);
  icd_wmb(d);
  CHECK(icd_fence(d) == ICD_OK, "barrier and fence");
  icd_dma_t m;
  CHECK(icd_dma_alloc(d, 10000, &m) == ICD_OK && m.npages == 3 && m.view.ptr, "a DMA buffer of 3 pages, mapped");
  uint8_t odd[3] = {1, 2, 3};
  CHECK(icd_wr(&m.view, 4097, odd, 3) == ICD_OK, "host memory takes any alignment");
  CHECK(icd_wr(&m.view, m.size - 1, odd, 3) == ICD_EINVAL, "but not past its end");
  CHECK(icd_state(d, NULL, 0) == ICD_ST_MISUSE, "which latches: a driver bug");
  CHECK(icd_rd32(&b0, 0x100, &v) == ICD_ELOST && v == 0xffffffffu, "and from then every access fails at once, reading all ones");
  icd_dma_free(d, &m);
  icd_close(d);
}
#if !defined(XPORT_OLD) && !defined(XPORT_PREV)
// Failed opens must not count as live sessions and hide the real session's first cause.
static void c_open_failed_count(void) {
  icd_dev_t *alive = NULL, *failed = NULL;
  char path[400];
  snprintf(path, sizeof(path), "%s/no-such-server.sock", g_dir);
  CHECK(icd_open_null(0, &alive) == ICD_OK, "control null session opened");
  if (!alive) return;
  CHECK(icd_open_tinygpu(path, &failed) != ICD_OK && !failed, "a missing socket refuses the open");
  CHECK(icd_sole_session() == alive->serial, "a failed connect must not count as another live session");
  icd_close(alive);
}
static void null_map_failed_count(int bar) {
  icd_dev_t *alive = NULL, *failed = NULL;
  CHECK(icd_open_null(0, &alive) == ICD_OK, "control session opened");
  if (!alive) return;
  g_fail_null_map = bar + 1;
  int rc = icd_open_null(0, &failed);
  g_fail_null_map = 0;
  CHECK(rc == ICD_EFULL && !failed, "BAR %d mapping failure refuses open", bar);
  CHECK(icd_sole_session() == alive->serial, "BAR %d failure leaves the original session sole", bar);
  if (failed) icd_close(failed);
  icd_close(alive);
}
static void c_null_map0_failed_count(void) { null_map_failed_count(0); }
static void c_null_map1_failed_count(void) { null_map_failed_count(1); }
static void c_open_full_count(void) {
  icd_dev_t *alive = NULL, *failed = NULL;
  if (start_mock(NULL)) { CHECK(0, "mock opened"); return; }
  CHECK(icd_open_null(0, &alive) == ICD_OK, "control null session opened");
  if (!alive) return;
  int slots[16];
  for (int i = 0; i < 16; i++) slots[i] = icd_session_fd_add(0);
  CHECK(icd_open_tinygpu(g_sock, &failed) == ICD_EFULL && !failed, "a full descriptor registry refuses the open");
  for (int i = 0; i < 16; i++) icd_session_fd_del(slots[i]);
  CHECK(icd_sole_session() == alive->serial, "the refused registered open must not count as live");
  icd_close(alive);
}
#endif
static void c_null_mapped(void) { null_windows(0); }
static void c_null_rpc(void) { null_windows(ICD_NULL_RPC); }
static void c_null_rules(void) {
  icd_dev_t *d;
  icd_bar_t b0;
  uint32_t v;
  icd_open_null(0, &d);
  icd_bar_open(d, 0, 0, 0, &b0);
  CHECK(icd_rd32(&b0, 0x102, &v) == ICD_EINVAL, "a misaligned word on device memory is refused");
  icd_close(d);
  icd_open_null(0, &d);
  CHECK(icd_cfg_wr(d, 4, 2, 0x10002) == ICD_EINVAL && icd_state(d, NULL, 0) == ICD_ST_MISUSE, "a config value wider than its size is refused (L8)");
  icd_close(d);
  icd_open_null(0, &d);
  CHECK(icd_cfg_rd(d, 4095, 2, &v) == ICD_EINVAL, "a config read past 4 KB is refused");
  icd_close(d);
  icd_open_null(0, &d);
  CHECK(icd_bar_open(d, 0, 0x1000, (16u << 20), &b0) == ICD_EINVAL && icd_state(d, NULL, 0) == ICD_ST_OK, "a window past its BAR is refused, setup only: no latch");
  CHECK(icd_bar_open(d, 6, 0, 0, &b0) == ICD_EINVAL, "bar 6 is refused");
  icd_bar_t closed;
  memset(&closed, 0, sizeof(closed));
  CHECK(icd_rd32(&closed, 0, &v) == ICD_EINVAL, "a closed window is refused");
  icd_tok_t t = {0};
  icd_bar_open(d, 0, 0, 0, &b0);
  CHECK(icd_rd_take(&b0, &t, &v, 4) == ICD_EINVAL && icd_state(d, NULL, 0) == ICD_ST_MISUSE, "a token never issued is refused");
  icd_close(d);
  icd_open_null(0, &d);
  icd_cfg_wr(d, 4, 2, 0x0406);
  CHECK(icd_quiesce(d) == ICD_BM_OFF, "quiesce clears bus mastering and reads it back");
  icd_cfg_rd(d, 4, 2, &v);
  CHECK(v == 0x0402, "memory decode kept, mastering off (%#x)", v);
  unsigned long resets;
  CHECK(icd_reset(d) == ICD_OK, "a reset");
  icd_null_counts(d, &resets, NULL);
  CHECK(resets == 1, "counted");
  // the fork rule on the mapped path: the child's window refuses without touching memory it shares with nothing here
  icd_bar_open(d, 0, 0, 0, &b0);
  pid_t c = fork();
  if (c == 0) _exit(icd_wr32(&b0, 0, 1) == ICD_EFORK && icd_state(d, NULL, 0) == ICD_ST_FOREIGN ? 0 : 1);
  int st;
  waitpid(c, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "in a forked child a mapped window refuses too (ICD_EFORK)");
  CHECK(icd_wr32(&b0, 0, 1) == ICD_OK, "and the parent's still works");
  icd_close(d);
}
// the null device's ops through RPC windows, eight threads at once: serialised, nothing latches, every count right
static icd_dev_t *g_nd;
static void *null_main(void *a) {
  int id = (int)(intptr_t)a;
  icd_bar_t b1;
  if (icd_bar_open(g_nd, 1, (uint64_t)id << 20, 1 << 20, &b1)) { atomic_fetch_add(&g_bad, 1); return NULL; }
  for (int i = 0; i < 500; i++) {
    uint32_t v = 0, w = (uint32_t)(id << 24 | i), back = 0;
    if (icd_cfg_rd(g_nd, 0, 2, &v) || v != 0x10de) atomic_fetch_add(&g_bad, 1);
    if (icd_wr32(&b1, (uint64_t)(i % 64) * 4, w) || icd_rd32(&b1, (uint64_t)(i % 64) * 4, &back) || back != w) atomic_fetch_add(&g_bad, 1);
    if (icd_fence(g_nd)) atomic_fetch_add(&g_bad, 1);
    if (i % 100 == 0) { icd_dma_t m; if (icd_dma_alloc(g_nd, 8192, &m)) atomic_fetch_add(&g_bad, 1); else icd_dma_free(g_nd, &m); }
  }
  return NULL;
}
static void c_null_threads(void) {
  CHECK(icd_open_null(ICD_NULL_RPC, &g_nd) == ICD_OK, "the null device, RPC windows");
  pthread_t th[NTHR];
  for (int i = 0; i < NTHR; i++) pthread_create(&th[i], NULL, null_main, (void *)(intptr_t)i);
  for (int i = 0; i < NTHR; i++) pthread_join(th[i], NULL);
  unsigned long fences = 0;
  icd_null_counts(g_nd, NULL, &fences);
  CHECK(atomic_load(&g_bad) == 0 && icd_state(g_nd, NULL, 0) == ICD_ST_OK, "%d threads x 500 calls: %d wrong, state %d", NTHR,
        atomic_load(&g_bad), icd_state(g_nd, NULL, 0));
  CHECK(fences == NTHR * 500ul, "every fence counted (%lu)", fences);
  icd_close(g_nd);
}
// fork while another thread is inside the session lock (the verifier's repro): the child's copy of the lock may be
// held by a thread that does not exist there. Every exported call that takes the lock refuses in the child (ICD_EFORK,
// -1, zeros) without touching it, so no child hangs. Ten forks each of a replay and a null device, a thread of the
// parent looping on the locking calls throughout.
static icd_dev_t *g_fd_dev;
static _Atomic int g_fspin;
static void *fork_spin(void *a) {
  int isnull = (int)(intptr_t)a;
  icd_replay_stats_t st;
  unsigned long x, y;
  uint32_t v;
  while (atomic_load(&g_fspin)) {
    if (isnull) { icd_null_counts(g_fd_dev, &x, &y); icd_cfg_rd(g_fd_dev, 0, 4, &v); }
    else { icd_replay_stats(g_fd_dev, &st); icd_replay_expect_write(g_fd_dev, 1, "spin"); }
  }
  return NULL;
}
static void fork_locks(int isnull) {
  char pre[400];
  if (isnull) CHECK(icd_open_null(ICD_NULL_RPC, &g_fd_dev) == ICD_OK, "a null device, RPC windows");
  else {
    snprintf(pre, sizeof(pre), "%s/rf%d", g_dir, (int)getpid());
    char tp[420];
    snprintf(tp, sizeof(tp), "%s.trace", pre);
    FILE *f = fopen(tp, "w");
    for (int i = 0; i < 64; i++) fputs("cfgr 0 4 0x10de\n", f);
    fclose(f);
    CHECK(icd_open_replay(pre, &g_fd_dev) == ICD_OK, "a replay device: %s", icd_last_error());
  }
  if (!g_fd_dev) return;
  atomic_store(&g_fspin, 1);
  pthread_t th;
  pthread_create(&th, NULL, fork_spin, (void *)(intptr_t)isnull);
  sleep_ms(10);
  int hung = 0, wrong = 0;
  for (int i = 0; i < 10; i++) {
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
      alarm(2);   // a hang ends as SIGALRM
      int ok = 1;
      uint32_t v = 0;
      if (isnull) {
        unsigned long r = 9, fe = 9;
        icd_null_counts(g_fd_dev, &r, &fe);
        ok &= r == 0 && fe == 0;
      } else {
        icd_replay_stats_t st;
        ok &= icd_replay_stats(g_fd_dev, &st) == ICD_EFORK && icd_replay_gap(g_fd_dev, 1, 1, "x") == ICD_EFORK &&
              icd_replay_expect_write(g_fd_dev, 1, "x") == ICD_EFORK && icd_replay_forgiven_table(g_fd_dev, stdout) == ICD_EFORK;
        icd_replay_break_books_for_test(g_fd_dev);
      }
      ok &= icd_cfg_rd(g_fd_dev, 0, 4, &v) == ICD_EFORK;
      icd_close(g_fd_dev);
      _exit(ok ? 0 : 1);
    }
    int st = 0;
    waitpid(c, &st, 0);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) hung++;
    else if (!WIFEXITED(st) || WEXITSTATUS(st)) wrong++;
  }
  atomic_store(&g_fspin, 0);
  pthread_join(th, NULL);
  CHECK(hung == 0, "no forked child hung on a lock its parent held (%d of 10 hung)", hung);
  CHECK(wrong == 0, "every locking call refused in the child (%d of 10 children saw otherwise)", wrong);
  CHECK(icd_state(g_fd_dev, NULL, 0) == ICD_ST_OK, "and the parent's device is untouched");
  icd_close(g_fd_dev);
}
static void c_fork_locks_replay(void) { fork_locks(0); }
static void c_fork_locks_null(void) { fork_locks(1); }
// a signal handler that re-enters the transport on the thread inside it: refused (MISUSE), never a deadlock
static volatile sig_atomic_t g_reent_rc = 99;
static void reent_handler(int s) { (void)s; uint32_t v; g_reent_rc = icd_cfg_rd(D, 0, 2, &v); }
static void *usr1_later(void *a) { (void)a; sleep_ms(100); pthread_kill(g_main, SIGUSR1); return NULL; }
static void c_reenter(void) {
  if (peer_start(P_DELAY_CFG, 300)) return;
  if (icd_open_tinygpu(PEER.path, &D)) { CHECK(0, "open"); return; }
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = reent_handler;
  sigaction(SIGUSR1, &sa, NULL);
  g_main = pthread_self();
  pthread_t t;
  pthread_create(&t, NULL, usr1_later, NULL);
  uint32_t v;
  uint64_t t0 = now_ns();
  icd_cfg_rd(D, 0, 2, &v);   // the handler lands inside this, re-enters, and is refused
  pthread_join(t, NULL);
  CHECK(g_reent_rc == ICD_EBUSY && ms_since(t0) < 2000, "the re-entering call is refused at once (rc %d)", (int)g_reent_rc);
  CHECK(icd_state(D, NULL, 0) == ICD_ST_MISUSE, "and latches MISUSE: the transport is not async-signal-safe");
}
// TinyGPU quiesce on a healthy session; a reset; ops after the server goes
static void c_quiesce_ok(void) {
  if (start_open((const char *[]){"MOCK_TG_PCI_COMMAND=0x0406", NULL})) return;
  CHECK(icd_quiesce(D) == ICD_BM_OFF, "bus mastering off, read back");
  uint32_t v = 0;
  CHECK(icd_cfg_rd(D, 4, 2, &v) == ICD_OK && v == 0x0402, "PCI_COMMAND now %#x", v);
  CHECK(icd_reset(D) == ICD_OK && icd_fence(D) == ICD_OK, "reset and fence answer");
  tgc_stop(&g_mp);
  CHECK(icd_cfg_rd(D, 0, 2, &v) == ICD_ELOST && icd_state(D, NULL, 0) == ICD_ST_LOST, "with the server gone a call latches LOST");
  CHECK(icd_quiesce(D) == ICD_BM_UNKNOWN, "and quiesce says unknown, never off");
}
// the fork guard without the atfork handler: the generation agrees, only the pid does not (a child that skipped
// pthread_atfork). Nothing reaches the session; the opener's session goes on.
static void c_fork_pid(void) {
  if (peer_start(P_NORMAL, 0)) return;
  if (icd_open_tinygpu(PEER.path, &D)) { CHECK(0, "open"); return; }
  icd_bar_t b0;
  icd_bar_open(D, 0, 0, 0, &b0);
  int before = atomic_load(&PEER.nreq);
  pid_t real = D->owner;
  D->owner = real + 100000;
  uint32_t v = 0;
  icd_tok_t tk;
  CHECK(icd_cfg_rd(D, 0, 2, &v) == ICD_EFORK && icd_rd32(&b0, 0, &v) == ICD_EFORK && icd_wr32(&b0, 0, 1) == ICD_EFORK &&
        icd_rd_issue(&b0, 0, 4, &tk) == ICD_EFORK && icd_cfg_wr(D, 4, 2, 0) == ICD_EFORK && icd_fence(D) == ICD_EFORK,
        "every op of a process that is not the opener is refused");
  CHECK(icd_quiesce(D) == ICD_BM_UNKNOWN, "a quiesce there says unknown");
  icd_dma_t m;
  CHECK(icd_dma_alloc(D, 4096, &m) == ICD_EFORK, "and so does a DMA allocation");
  sleep_ms(30);
  CHECK(atomic_load(&PEER.nreq) == before, "nothing reached the session (%d requests, %d before)", atomic_load(&PEER.nreq), before);
  D->owner = real;
  CHECK(icd_state(D, NULL, 0) == ICD_ST_OK && icd_cfg_rd(D, 0, 2, &v) == ICD_OK && v == 0x10de, "the opener's session goes on");
}
// two threads: the second waits for the first's call (the session lock), bounded by the first's deadline
static void c_busy(void) {
  if (peer_start(P_HOLD_CFG, 0)) return;
  if (icd_open_tinygpu(PEER.path, &D)) { CHECK(0, "open"); return; }
  icd_set_timeout(D, 1500);
  pthread_t t;
  pthread_create(&t, NULL, cl_waiter, NULL);
  for (int i = 0; i < 200 && !atomic_load(&PEER.marked); i++) sleep_ms(5);
  uint32_t v;
  uint64_t t0 = now_ns();
  int rc = icd_cfg_rd(D, 0, 2, &v);   // waits behind the held call, which then misses its deadline
  uint64_t el = ms_since(t0);
  CHECK(rc == ICD_ELOST && el >= 1000 && el < 3000, "a second thread waits behind the first, as long as the first's deadline (%llu ms, rc %d)",
        (unsigned long long)el, rc);
  CHECK(icd_state(D, NULL, 0) == ICD_ST_LOST && peer_after() == 0, "the first's loss is what latched; the second sent nothing");
  pthread_join(t, NULL);
}
// the lost classification (lost.c), the three kinds, and L4: a lost window has bus mastering cleared at the latch
static void lost_kind(int mode, int want) {
  if (peer_start(mode, 0)) return;
  if (icd_open_tinygpu(PEER.path, &D)) { CHECK(0, "open"); return; }
  icd_bar_t b0;
  icd_bar_open(D, 0, 0, 0, &b0);
  icd_lost_t l;
  icd_lost_init(&l, D, &b0);
  CHECK(icd_lost_probe(&l, "the test") == ICD_ELOST, "the probe finds the loss");
  CHECK(atomic_load(&l.kind) == want, "classified %s (got %s)", icd_lost_name(want), icd_lost_name(atomic_load(&l.kind)));
  if (want == ICD_LOST_WINDOW) CHECK(atomic_load(&PEER.pcicmd) == 0x0402, "bus mastering cleared at the latch (%#x)", atomic_load(&PEER.pcicmd));
  if (want == ICD_LOST_CARD) CHECK(atomic_load(&PEER.ncfgw) == 0, "nothing written to a card off the bus");
  CHECK(icd_lost_classify(&l, "again", 0) == want, "latched once");
}
static void c_lost_window(void) { lost_kind(P_WINDOW, ICD_LOST_WINDOW); }
static void c_lost_card(void) { lost_kind(P_CARD, ICD_LOST_CARD); }
static void c_lost_transport(void) {
  if (start_mock(NULL) || icd_open_tinygpu(g_sock, &D)) { CHECK(0, "open"); return; }
  icd_bar_t b0;
  icd_bar_open(D, 0, 0, 0, &b0);
  icd_lost_t l;
  icd_lost_init(&l, D, &b0);
  CHECK(icd_lost_probe(&l, "the test") == ICD_OK, "a healthy card is not lost");
  tgc_stop(&g_mp);
  CHECK(icd_lost_probe(&l, "the test") == ICD_ELOST && atomic_load(&l.kind) == ICD_LOST_TRANSPORT, "the server gone: transport lost");
}
// the deadline scales with a bulk transfer's size; a slow but steady server is not a wedged one
static void c_slow_bulk(void) {
  if (start_mock((const char *[]){"MOCK_TG_WRITE_LAG_MS=150", NULL}) || icd_open_tinygpu(g_sock, &D)) { CHECK(0, "open"); return; }
  icd_set_timeout(D, 400);
  icd_bar_t b1;
  icd_bar_open(D, 1, 0, 0, &b1);
  size_t n = 8u << 20;
  uint8_t *src = calloc(1, n);
  CHECK(icd_wr(&b1, 0, src, n) == ICD_OK && icd_fence(D) == ICD_OK, "8 MB through a server that lags 150 ms per write");
  free(src);
}
#endif

// ================= the case table =================
enum { RED, GREEN, NEWONLY };
typedef struct { const char *name; void (*fn)(void); int old; const char *note; int timeout_ms; } tcase_t;
#ifdef XPORT_OLD
#define N(f) NULL
#else
#define N(f) f
#endif
static const tcase_t CASES[] = {
  {"dma_split", c_dma_split, RED, "gap 5: macuda's one recvmsg takes 5 bytes as a short reply", 0},
  {"dma_eintr", c_dma_eintr, RED, "gap 5: an interrupted recvmsg fails the call, no latch", 0},
  {"long_error_300", c_long_error_300, RED, "gap 6: probe longmsg, 255 of 300 read, then a hang", 0},
  {"long_error_5000", c_long_error_5000, RED, "gap 6: past TG_MAX_ERRMSG", 0},
  {"mmio_len", c_mmio_len, RED, "gap 7: 4 bytes left on the socket", 0},
  {"wedged", c_wedged, RED, "gap 8: no wait is bounded", 0},
  {"dma_nofd", c_dma_nofd, GREEN, "gap 9: macuda refuses a reply with no descriptor", 0},
  {"dma_twofd", c_dma_twofd, RED, "gap 9: the second descriptor leaks", 0},
  {"dma_fderr", c_dma_fderr, RED, "gap 9: a descriptor on an error leaks", 0},
  {"dma_short", c_dma_short, RED, "gap 9: a short resp0 is mapped as given", 0},
  {"dma_segs33", c_dma_segs33, RED, "gap 9: any number of segments is walked", 0},
  {"dma_unterm", c_dma_unterm, RED, "gap 9: the segment count runs off the mapping", 0},
  {"dma_unaligned", c_dma_unaligned, RED, "gap 9: unaligned page addresses are taken", 0},
  {"write_64mb", c_write_64mb, RED, "gap 10: one message over 64 MB", 30000},
  {"window_past", c_window_past, RED, "gap 11: no bound at the window", 0},
  {"window_wrap", c_window_wrap, RED, "gap 11: bar_size - off wraps", 0},
  {"cfg_write_error", c_cfg_write_error, RED, "gap 20: cfg_write is void", 0},
  {"split_two", c_split_two, RED, "gap 21: one pending slot per connection", 0},
  {"split_signal", c_split_signal, RED, "gap 21: an interrupted recv desyncs the split read", 15000},
  {"eintr", c_eintr, RED, "gap 4: EINTR fails a transfer mid-frame, no latch", 30000},
  {"quiesce_absent", c_quiesce_absent, GREEN, "gap 24's analogue: tg_quiesce already skips 0xffff", 0},
  {"sig_rt_term", c_sig_rt_term, RED, "gap 1: probe reentry", 0},
  {"sig_rt_segv", c_sig_rt_segv, RED, "gap 1", 0},
  {"sig_rt_thread", c_sig_rt_thread, RED, "gap 1, shape 3: the crash on another thread", 0},
  {"sig_rt_nostdio", c_sig_rt_nostdio, RED, "gap 1 with stdio closed", 0},
  {"sig_mid_payload", c_sig_mid_payload, RED, "gap 2: the handler's header lands in the payload", 15000},
  {"sig_writer_other", c_sig_writer_other, RED, "the handler on another thread: macuda's quiesces on the session and hangs", 20000},
  {"sig_writer_blocked", c_sig_writer_blocked, RED, "the same, the writer blocking SIGTERM", 20000},
  {"threads", c_threads, RED, "eight threads at once: macuda has no exclusion", 20000},
  {"teardown_thread", c_teardown_thread, RED, "gap 3: atexit beside a call in flight", 0},
  {"fork_child", c_fork_child, RED, "gap 12: the child's teardown runs on the parent's session", 0},
  {"broken_stderr", c_broken_stderr, RED, "gap 13: tg_lose's fprintf raises SIGPIPE", 0},
  {"broken_stderr_sig", N(c_broken_stderr_sig), NEWONLY, "gap 13, the handler: macuda's is in tinynv.c", 0},
  {"disconnect_first", N(c_disconnect_first), NEWONLY, "gap 14 restated: macuda has no disconnect", 0},
  {"sig_ign", N(c_sig_ign), NEWONLY, "gap 15: macuda's handler is in tinynv.c", 0},
  {"host_handler", N(c_host_handler), NEWONLY, "gap 16: macuda's handler is in tinynv.c", 0},
  {"open_guard", N(c_open_guard), NEWONLY, "the guard, TINYNV_SOCKET, fd >= 3, exe_path.h", 0},
#if !defined(XPORT_OLD) && !defined(XPORT_PREV)
  {"open_failed_count", N(c_open_failed_count), NEWONLY, "a failed connect does not leak a live session", 0},
  {"null_map0_failed_count", N(c_null_map0_failed_count), NEWONLY, "failed BAR0 map releases the live session", 0},
  {"null_map1_failed_count", N(c_null_map1_failed_count), NEWONLY, "failed BAR1 map releases the live session", 0},
  {"open_full_count", N(c_open_full_count), NEWONLY, "a full session registry does not leak a live session", 0},
#endif
  {"null_mapped", N(c_null_mapped), NEWONLY, "the mapped path", 0},
  {"null_rpc", N(c_null_rpc), NEWONLY, "the same through ops", 0},
  {"null_rules", N(c_null_rules), NEWONLY, "bounds, alignment, config, tokens, quiesce, fork on the mapped path", 0},
  {"quiesce_ok", N(c_quiesce_ok), NEWONLY, "quiesce, reset, fence; the server gone", 0},
  {"fork_pid", N(c_fork_pid), NEWONLY, "gap 12: the pid check, without the atfork handler", 0},
  {"null_threads", N(c_null_threads), NEWONLY, "the null device's ops from eight threads", 0},
  {"fork_locks_replay", N(c_fork_locks_replay), NEWONLY, "fork while a thread holds the replay lock", 0},
  {"fork_locks_null", N(c_fork_locks_null), NEWONLY, "fork while a thread holds the null lock", 0},
  {"reenter", N(c_reenter), NEWONLY, "a handler re-entering on the thread inside the transport", 0},
  {"waits_behind", N(c_busy), NEWONLY, "a second thread waits behind a held call, bounded by its deadline", 0},
  {"lost_window", N(c_lost_window), NEWONLY, "lost.c: window, and L4", 0},
  {"lost_card", N(c_lost_card), NEWONLY, "lost.c: card", 0},
  {"lost_transport", N(c_lost_transport), NEWONLY, "lost.c: transport", 0},
  {"slow_bulk", N(c_slow_bulk), NEWONLY, "the deadline per MB", 15000},
};
#define NCASES ((int)(sizeof(CASES) / sizeof(CASES[0])))
#define CASE_TIMEOUT_MS 10000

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
  if (!done) { kill(-pid, SIGKILL); waitpid(pid, &status, 0); printf("  FAIL %s: HUNG, killed after %d ms\n", t->name, limit); }
  kill(-pid, SIGKILL);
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
  if (argc < 2) { fprintf(stderr, "usage: xporttest BUILD_DIR [--old] [CASE...]\n"); return 2; }
  int nsel = 0;
  const char *sel[64];
  for (int i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--old")) g_old = 1;
    else if (nsel < 64) sel[nsel++] = argv[i];
  }
#ifdef XPORT_OLD
  if (!g_old) { fprintf(stderr, "xporttest-old: built on macuda's transport; run it with --old\n"); return 2; }
  C = &OLD;
  // macuda's open spawns nothing with these (the audit's isolating environment): no watchdog, no rescue, no server
  setenv("TINYNV_WATCHDOG", "0", 1);
  setenv("TINYNV_EMERGENCY_BM", "0", 1);
  setenv("TINYNV_BMCLEAR_HELPER", "/nonexistent/tinynv-bmclear", 1);
  setenv("TINYGPU_APP", "/nonexistent/TinyGPU.app", 1);
  setenv("TINYGPU_SERVER_SCRIPT", "/nonexistent/tinygpu-server.sh", 1);
#else
  if (g_old) { fprintf(stderr, "xporttest: --old needs xporttest-old (make test-xport-red)\n"); return 2; }
  C = &NEW;
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);
  if (tgc_mkdtemp(g_dir, sizeof(g_dir))) { perror("mkdtemp"); return 1; }
  char fake[400];
  snprintf(fake, sizeof(fake), "%s/faketmp/", g_dir);   // never the real ${TMPDIR}
  mkdir(fake, 0700);
  setenv("TMPDIR", fake, 1);
  snprintf(g_mock, sizeof(g_mock), "%s/mock_tg", argv[1]);
  printf("xporttest (%s client): working in %s\n", C->name, g_dir);
  int total = 0, failed = 0, bad = 0;
  for (int i = 0; i < NCASES; i++) {
    const tcase_t *t = &CASES[i];
    int pick = !nsel;
    for (int k = 0; k < nsel; k++) pick |= !strcmp(sel[k], t->name);
    if (!pick) continue;
    if (g_old && (t->old == NEWONLY || !t->fn)) { printf("%-18s skipped on OLD: %s\n", t->name, t->note); continue; }
    printf("%s\n", t->name);
    int nc = 0, nf = 0;
    run_case(t, &nc, &nf);
    total += nc;
    failed += nf;
    if (g_old) {
      int as_expected = t->old == RED ? nf > 0 : nf == 0;
      printf("  -> %s on OLD: %d of %d checks failed; expected %s (%s)%s\n", nf ? "RED" : "green", nf, nc, t->old == RED ? "RED" : "green",
             t->note, as_expected ? "" : "  <-- NOT AS EXPECTED");
      bad += !as_expected;
    }
  }
  if (g_old) {
    printf("xporttest --old: %d checks run, %d failed; %d case(s) not as expected (logs in %s)\n", total, failed, bad, g_dir);
    return bad || !total ? 1 : 0;
  }
  printf("xporttest: %d checks run, %d failed (logs in %s)\n", total, failed, g_dir);
  return failed || !total ? 1 : 0;
}
