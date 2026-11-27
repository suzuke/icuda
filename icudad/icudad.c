


#include "../common/tg_conn.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CBUF (256 << 10)


static uint64_t g_up_ms = 30000;

static uint64_t g_drain_ms = 30000;
static uint64_t g_clear_ms = 5000;
static uint64_t g_client_ms = 30000;
static uint64_t g_retry_ms = 1000;
static uint64_t g_retry_max_ms = 60000;
static uint64_t g_reconnect_ms = 10000;

static tg_conn_t g_up;
static int g_kq = -1;
static int kq_watch(int fd, int on);
static int g_up_fd = -1, g_lis = -1, g_wake[2] = {-1, -1}, g_ctl[2] = {-1, -1};
static const char *g_listen_path, *g_upath, *g_cold_helper;
static uint64_t g_cold_ms = 45000;
static int g_cold_due;
static _Atomic int g_cold_active;
static _Atomic int g_cold_unreaped;
static int g_readonly, g_card, g_real_ok;


static _Atomic int g_term;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "g_term is stored from a signal handler");

static int stop_serving(void) { return g_term && !g_cold_active; }
static unsigned g_session;
static unsigned g_upsess = 1;
static unsigned long g_sess_dma;
static _Atomic int g_sess_confirmed;
static _Atomic unsigned long g_sess_replies;

static unsigned long g_sess_forwarded;


static uint64_t g_confirm_ms = 10000;

static unsigned long g_defer_max = 64;

static int g_confirm_start;
static int g_confirming;
static int g_wedged;
static int g_dirty;

static unsigned long g_n_req, g_n_posted, g_n_cmdreg, g_n_map, g_n_mapfd, g_n_dropped, g_n_cut, g_n_refused, g_n_unknown;
static unsigned long g_n_burst;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));


static int g_stats;
static uint64_t g_stats_ms;
#define ST_CMDS 16
static _Atomic uint64_t g_st_n[ST_CMDS], g_st_b[ST_CMDS];
enum { H_QUEUE, H_UP, H_DELIVER, H_TOTAL, H_N };
#define H_BUCKETS 720
typedef struct { uint32_t c[H_N][H_BUCKETS]; uint64_t n; } hist_t;
static hist_t g_h_sess, g_h_ivl;
static int hbucket(uint64_t ns) {
  uint64_t us = ns / 1000;
  if (us < 128) return (int)us;
  int e = 63 - __builtin_clzll(us);
  int b = 128 + (e - 7) * 16 + (int)((us >> (e - 4)) & 15);
  return b < H_BUCKETS ? b : H_BUCKETS - 1;
}
static double hvalue(int b) {
  if (b < 128) return b + 0.5;
  int e = (b - 128) / 16 + 7, m = (b - 128) % 16;
  return (double)((16ull + (uint64_t)m) << (e - 4)) + (double)(1ull << (e - 4)) / 2;
}
static double hpct(const uint32_t *c, uint64_t n, double p) {
  if (!n) return 0;
  uint64_t want = (uint64_t)(p * (double)(n - 1)) + 1, seen = 0;
  for (int b = 0; b < H_BUCKETS; b++) if ((seen += c[b]) >= want) return hvalue(b);
  return hvalue(H_BUCKETS - 1);
}
static void hadd(hist_t *h, uint64_t t_in, uint64_t t_q, uint64_t t_rep, uint64_t t_out) {
  uint64_t v[H_N] = {t_q - t_in, t_rep - t_q, t_out - t_rep, t_out - t_in};
  for (int k = 0; k < H_N; k++) h->c[k][hbucket(v[k])]++;
  h->n++;
}
static void st_count(uint8_t cmd, uint64_t bytes) {
  unsigned i = cmd < ST_CMDS - 1 ? cmd : ST_CMDS - 1;
  atomic_fetch_add_explicit(&g_st_n[i], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_st_b[i], bytes, memory_order_relaxed);
}
static const char *st_name(unsigned i) {
  static const char *n[ST_CMDS] = {"PROBE", "MAP_BAR", "MAP_SYSMEM_FD", "CFG_READ", "CFG_WRITE", "RESET", "MMIO_READ", "MMIO_WRITE",
                                   "MAP_SYSMEM", "SYSMEM_READ", "SYSMEM_WRITE", "RESIZE_BAR", "PING", "cmd13", "cmd14", "other"};
  return n[i];
}

static void st_line(const char *what, const uint64_t *prev, const hist_t *h, const char *extra) {
  char b[1800];
  size_t o = 0;
  uint64_t sync = 0, posted = 0;
  char per[1000];
  size_t po = 0;
  per[0] = 0;
  for (unsigned i = 0; i < ST_CMDS; i++) {
    uint64_t n = atomic_load_explicit(&g_st_n[i], memory_order_relaxed) - (prev ? prev[i] : 0);
    uint64_t by = atomic_load_explicit(&g_st_b[i], memory_order_relaxed) - (prev ? prev[ST_CMDS + i] : 0);
    if (!n) continue;
    if (i == CMD_MMIO_WRITE) posted += n; else sync += n;
    if (po < sizeof(per) - 80)
      po += (size_t)snprintf(per + po, sizeof(per) - po, "%s%s %llu (%llu B)", po ? ", " : "", st_name(i), (unsigned long long)n,
                             (unsigned long long)by);
  }
  o += (size_t)snprintf(b + o, sizeof(b) - o, "stats %s: %llu sync, %llu posted [%s]; %llu replies timed", what, (unsigned long long)sync,
                        (unsigned long long)posted, per, (unsigned long long)h->n);
  static const char *hn[H_N] = {"queue", "upstream", "deliver", "in icudad"};
  for (int k = 0; k < H_N && h->n; k++)
    o += (size_t)snprintf(b + o, sizeof(b) - o, "; %s p50 %.1f p99 %.1f us", hn[k], hpct(h->c[k], h->n, .5), hpct(h->c[k], h->n, .99));
  say("%s%s", b, extra);
}
static void st_snap(uint64_t *snap) {
  for (unsigned i = 0; i < ST_CMDS; i++) {
    snap[i] = atomic_load_explicit(&g_st_n[i], memory_order_relaxed);
    snap[ST_CMDS + i] = atomic_load_explicit(&g_st_b[i], memory_order_relaxed);
  }
}
static qos_class_t g_qos_reply;
static void st_qos(qos_class_t *out) { int rel; if (pthread_get_qos_class_np(pthread_self(), out, &rel)) *out = QOS_CLASS_UNSPECIFIED; }
static const char *qos_name(qos_class_t c) {
  switch (c) {
  case QOS_CLASS_USER_INTERACTIVE: return "user-interactive";
  case QOS_CLASS_USER_INITIATED: return "user-initiated";
  case QOS_CLASS_DEFAULT: return "default";
  case QOS_CLASS_UTILITY: return "utility";
  case QOS_CLASS_BACKGROUND: return "background";
  default: return "unspecified";
  }
}
static uint64_t g_t_in;
static uint64_t g_t_sess;

static uint8_t *g_cut;
static uint64_t g_cut_len;
static tg_req_t g_cut_req;

static uint8_t *g_msg, *g_rbuf;
static size_t g_msg_cap, g_rbuf_cap;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
  char line[2048];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line + 8, sizeof(line) - 9, fmt, ap);
  va_end(ap);
  memcpy(line, "icudad: ", 8);
  size_t len = 8 + (n < 0 ? 0 : (size_t)n < sizeof(line) - 9 ? (size_t)n : sizeof(line) - 10);
  line[len++] = '\n';
  (void)!write(2, line, len);
}
static double ms_since(uint64_t t0) { return (double)(tg_now_ns() - t0) / 1e6; }


static const int TERM_SIGS[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGALRM, SIGUSR1, SIGUSR2, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGEMT};
static const char *signame(int s) {
  switch (s) {
  case SIGHUP: return "SIGHUP";
  case SIGINT: return "SIGINT";
  case SIGQUIT: return "SIGQUIT";
  case SIGTERM: return "SIGTERM";
  case SIGALRM: return "SIGALRM";
  case SIGUSR1: return "SIGUSR1";
  case SIGUSR2: return "SIGUSR2";
  case SIGXCPU: return "SIGXCPU";
  case SIGXFSZ: return "SIGXFSZ";
  case SIGVTALRM: return "SIGVTALRM";
  case SIGPROF: return "SIGPROF";
  case SIGEMT: return "SIGEMT";
  case SIGTRAP: return "SIGTRAP";
  case SIGSYS: return "SIGSYS";
  default: return "a signal";
  }
}


static void on_signal(int sig) {
  int e = errno;
  atomic_store_explicit(&g_term, sig, memory_order_relaxed);
  if (g_wake[1] >= 0) (void)!write(g_wake[1], "x", 1);
  if (g_ctl[1] >= 0) (void)!write(g_ctl[1], "x", 1);
  errno = e;
}


static void *watch_supervisor(void *arg) {
  int kq = (int)(intptr_t)arg;
  struct kevent ev;
  int n;
  do n = kevent(kq, NULL, 0, &ev, 1, NULL); while (n < 0 && errno == EINTR);
  if (n == 1) say("supervisor exited; stopping and clearing the current session");
  else say("supervisor watch failed (%s); stopping and clearing the current session", strerror(errno));
  close(kq);
  on_signal(SIGTERM);
  return NULL;
}
static int start_supervisor_watch(pid_t parent) {
  if (getppid() != parent) { say("supervisor is already gone; not connecting upstream"); return -1; }
  int kq = kqueue();
  if (kq < 0) return -1;
  struct kevent ch;
  EV_SET(&ch, (uintptr_t)parent, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
  if (fcntl(kq, F_SETFD, FD_CLOEXEC) || kevent(kq, &ch, 1, NULL, 0, NULL) || getppid() != parent) {
    close(kq);
    return -1;
  }
  pthread_t thread;
  int rc = pthread_create(&thread, NULL, watch_supervisor, (void *)(intptr_t)kq);
  if (rc) { close(kq); errno = rc; return -1; }
  pthread_detach(thread);
  return 0;
}
static void on_trap_sys(int sig, siginfo_t *si, void *uc) {
  (void)uc;
  if (si && si->si_pid != 0 && si->si_pid != getpid()) { on_signal(sig); return; }
  signal(sig, SIG_DFL);
  raise(sig);
}
static void wake_clear(void) {
  char b[64];
  while (read(g_wake[0], b, sizeof(b)) > 0) {}
}

static void wedged(const char *why, int retry);


static int peer_gone(const char *cause) {
  if (strstr(cause, "refused the session")) return g_sess_replies == 0;
  return strstr(cause, "the peer ended the stream") || strstr(cause, strerror(EPIPE)) || strstr(cause, strerror(ECONNRESET)) ||
         strstr(cause, strerror(ENOTCONN));
}


static void upstream_gone(const char *when) __attribute__((noreturn));
static void upstream_gone(const char *when) {
  char why[256];
  tg_conn_state(&g_up, why, sizeof(why));
  if (!peer_gone(why)) {
    char w[400];
    snprintf(w, sizeof(w), "the upstream socket failed %s (%s), but nothing shows that the server ended the session", when, why);
    wedged(w, 0);
    _exit(1);
  }
  if (strstr(why, "refused the session"))
    say("upstream refused the session (server.c:192-196, no driver) %s: %s; upstream lost, exiting 1", when, why);
  else
    say("upstream lost %s (%s). The server ended the session itself, so bus mastering is as that session left it and "
        "icudad can no longer clear it. Operator: when the TinyGPU server is back, run the one-shot bus-master clear "
        "ICUDA_BMCLEAR_REAL_OK=1 \"$HOME/.local/libexec/icuda/icuda-bmclear\" --real. With another install prefix, "
        "use its libexec/icuda/icuda-bmclear; or from the iCuda worktree root run "
        "ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real. Exiting 1", when, why);
  if (g_listen_path) unlink(g_listen_path);
  _exit(1);
}

static int up_connect(void) {
  int fd = g_real_ok ? tg_connect_unguarded(g_upath) : tg_connect(g_upath);
  if (fd < 0) return -1;
  tg_conn_init(&g_up, fd);
  g_up_fd = fd;
  g_sess_dma = 0;
  g_sess_replies = 0;
  g_sess_confirmed = 0;
  g_sess_forwarded = 0;
  return 0;
}


static _Atomic int g_c_end;
static int delivers_after(int c);


static int wait_client(int fd, short ev, uint64_t deadline, int stoppable, int wfd) {
  for (;;) {
    if (stoppable) {
      int c = atomic_load(&g_c_end);
      if (stop_serving() || (c && !delivers_after(c))) return -1;
    }
    uint64_t now = tg_now_ns();
    if (now >= deadline) return 0;
    uint64_t ms = (deadline - now + 999999u) / 1000000u;
    struct pollfd p[2] = {{.fd = fd, .events = ev}, {.fd = wfd, .events = POLLIN}};
    int n = poll(p, 2, ms > 600000 ? 600000 : (int)ms);
    if (n < 0 && errno != EINTR) return 0;
    if (n > 0 && p[0].revents) return 1;
    if (n > 0 && p[1].revents) { char b[64]; while (read(wfd, b, sizeof(b)) > 0) {} }
  }
}

static int cl_send_x(int fd, const void *buf, size_t len, int pass, uint64_t deadline, int stoppable, int wfd) {
  size_t off = 0;
  while (off < len) {
    union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cb;
    struct iovec iov = {.iov_base = (uint8_t *)buf + off, .iov_len = len - off};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
    if (pass >= 0) {
      memset(&cb, 0, sizeof(cb));
      m.msg_control = cb.b;
      m.msg_controllen = sizeof(cb.b);
      struct cmsghdr *c = CMSG_FIRSTHDR(&m);
      c->cmsg_level = SOL_SOCKET;
      c->cmsg_type = SCM_RIGHTS;
      c->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(c), &pass, sizeof(int));
    }
    ssize_t n = sendmsg(fd, &m, MSG_DONTWAIT);
    if (n > 0) { off += (size_t)n; pass = -1; continue; }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_client(fd, POLLOUT, deadline, stoppable, wfd) == 1) continue;
    return -1;
  }
  return 0;
}

static int cl_send(int fd, const void *buf, size_t len, int pass, uint64_t deadline) { return cl_send_x(fd, buf, len, pass, deadline, 1, g_ctl[0]); }
static void client_socket(int cfd) {
  int one = 1, lowat = 2048;
  setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  setsockopt(cfd, SOL_SOCKET, SO_SNDLOWAT, &lowat, sizeof(lowat));
  int fl = fcntl(cfd, F_GETFD);
  if (fl != -1) fcntl(cfd, F_SETFD, fl | FD_CLOEXEC);
  fl = fcntl(cfd, F_GETFL);
  if (fl != -1) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
}


static const char WEDGED_MSG[] =
    "icudad is WEDGED: the TinyGPU server did not answer in time, or its stream broke, while bus mastering may be on. "
    "icudad keeps the session open and retries the clear; it is not serving. See icudad's log.";
_Static_assert(sizeof(WEDGED_MSG) - 1 <= TG_MAX_ERRMSG, "a client's tg_resp_check takes messages up to TG_MAX_ERRMSG");


static const char QUEUED_MSG[] =
    "icudad is not serving: its session with the TinyGPU server has not been served yet (the server serves one client at "
    "a time and is serving another process, or is stuck). icudad retries; see icudad's log.";
_Static_assert(sizeof(QUEUED_MSG) - 1 <= TG_MAX_ERRMSG, "a client's tg_resp_check takes messages up to TG_MAX_ERRMSG");
static const char COLD_MSG[] = "icudad is running its bounded cold helper after the previous client; retry shortly";
static const char DIRTY_MSG[] =
    "icudad is not serving: its cold helper did not confirm the card cold after the last session (it failed, crashed, timed "
    "out or could not start), so the next client could see what that session left. icudad retries the helper; see icudad's log.";
_Static_assert(sizeof(DIRTY_MSG) - 1 <= TG_MAX_ERRMSG, "a client's tg_resp_check takes messages up to TG_MAX_ERRMSG");
static void refuse_client(int cfd) {
  client_socket(cfd);
  if (wait_client(cfd, POLLIN, tg_deadline_ms(1000), 0, g_wake[0]) == 1) {
    uint8_t h[sizeof(tg_req_t)];
    (void)!recv(cfd, h, sizeof(h), 0);
  }
  int queued = g_confirming && !g_sess_confirmed;
  int dirty = g_dirty && !g_wedged;
  const char *msg = g_cold_active ? COLD_MSG : queued ? QUEUED_MSG : dirty ? DIRTY_MSG : WEDGED_MSG;
  size_t len = strlen(msg);
  tg_resp_t r = {.status = 1, .resp0 = len, .resp1 = 0};
  uint64_t dl = tg_deadline_ms(1000);
  if (cl_send_x(cfd, &r, sizeof(r), -1, dl, 0, g_wake[0]) == 0) (void)cl_send_x(cfd, msg, len, -1, dl, 0, g_wake[0]);
  close(cfd);
  say("%s: refused a client (server.c's refusal shape, with icudad's message)",
      g_cold_active ? "cold helper running" : queued ? "WEDGED, session not served yet" : dirty ? "card not confirmed cold" : "WEDGED");
}


enum { R_EOF = 1, R_CLIENT_ERR, R_CLIENT_GONE, R_VIOLATION, R_UPSTREAM, R_TERM, R_INTERNAL };
static const char *reason_name(int r) {
  switch (r) {
  case R_EOF: return "end of file";
  case R_CLIENT_ERR: return "receive error";
  case R_CLIENT_GONE: return "a reply it could not take";
  case R_VIOLATION: return "a protocol violation";
  case R_UPSTREAM: return "an upstream fault";
  case R_TERM: return "icudad asked to exit";
  case R_INTERNAL: return "an internal failure";
  default: return "?";
  }
}


static void note_request(const tg_req_t *q) {
  g_n_req++;
  if (g_stats) st_count(q->cmd, q->cmd == CMD_MMIO_WRITE ? q->arg1 : q->cmd == CMD_MMIO_READ ? q->arg1 : 0);
  if (!tg_req_answered(q->cmd)) g_n_posted++;
  if (q->cmd == CMD_CFG_WRITE && q->arg0 == TG_PCI_COMMAND) {
    g_n_cmdreg++;
    say("CFG_WRITE PCI_COMMAND <- %#llx (size %llu, bus master %s)", (unsigned long long)q->arg2,
        (unsigned long long)q->arg1, q->arg2 & TG_PCI_COMMAND_MASTER ? "on" : "off");
  } else if (q->cmd == CMD_MAP_SYSMEM_FD || q->cmd == CMD_MAP_SYSMEM) {
    if (q->cmd == CMD_MAP_SYSMEM_FD) g_n_mapfd++; else g_n_map++;
    say("%s size %llu", q->cmd == CMD_MAP_SYSMEM_FD ? "MAP_SYSMEM_FD" : "MAP_SYSMEM", (unsigned long long)q->arg0);
  }
}
static void up_failed(unsigned cmd, int rc) {
  char why[256];
  int st = tg_conn_state(&g_up, why, sizeof(why));
  if (st == TG_CONN_PEER)
    say("upstream reply to command %u is out of contract (%s): a protocol violation; nothing of it forwarded, the client is dropped", cmd, why);
  else
    say("upstream call failed (command %u, rc %d): %s%s%s; the client is dropped%s", cmd, rc, tg_conn_state_name(st), *why ? ": " : "", why,
        st == TG_CONN_LATE && !g_sess_confirmed
            ? ". This upstream session has had no reply yet: the server is probably serving another process (server.c takes "
              "one client at a time, server.c:274), and icudad's connection waits in its queue"
            : "");
}


static void keep_cut(const tg_req_t *q, const void *payload, uint64_t pay) {
  free(g_cut);
  g_cut = NULL;
  g_cut_len = 0;
  if (!pay) return;
  g_cut = malloc((size_t)pay);
  if (!g_cut) { say("out of memory keeping a cut request's %llu-byte payload: the drain cannot finish it", (unsigned long long)pay); return; }
  memcpy(g_cut, payload, (size_t)pay);
  g_cut_len = pay;
  g_cut_req = *q;
}
static int grow(uint8_t **b, size_t *cap, size_t need) {
  if (*cap >= need) return 0;
  free(*b);
  *b = malloc(need);
  *cap = *b ? need : 0;
  return *b ? 0 : -1;
}


#define QMAX 1024
#define OWED_LIMIT 192
#define REPLY_BUDGET (4u << 20)
#define OUTBUF (64u << 10)
#define TICK_MS 20
_Static_assert(OWED_LIMIT + TG_BATCH_N <= TG_OWED_MAX, "the engine's owed queue holds a full pipeline");
enum { I_UP = 1, I_LOCAL };
static struct item { uint8_t kind, cmd; uint64_t rlen, cap, budget, deadline, t_in, t_q; } g_q[QMAX];
static _Atomic unsigned g_qh, g_qt;
static _Atomic uint64_t g_up_in, g_up_out, g_bytes_in, g_bytes_out;
static _Atomic int g_r_end;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;

static tg_req_t g_bq[TG_BATCH_N];
static const void *g_bp[TG_BATCH_N];
static uint8_t g_bbuf[TG_BATCH_MAX];
static unsigned g_bn;
static size_t g_bwire, g_bpay;

static uint8_t g_out[OUTBUF];
static size_t g_outn;

static int kq_watch(int fd, int on) {
  struct kevent ch;
  EV_SET(&ch, fd, EVFILT_READ, on ? EV_ADD : EV_DELETE, 0, 0, NULL);
  return kevent(g_kq, &ch, 1, NULL, 0, NULL);
}
static void ctl_wake(void) { (void)!write(g_ctl[1], "x", 1); }


static struct { uint64_t in, q, rep; int on; } g_cur;
#define PEND_MAX 4096
static uint64_t g_pend[PEND_MAX][3];
static unsigned g_npend;
static void st_delivered(uint64_t in, uint64_t q, uint64_t rep, uint64_t out) {
  hadd(&g_h_sess, in, q, rep, out);
  hadd(&g_h_ivl, in, q, rep, out);
}
static int out_flush(int cfd) {
  if (!g_outn) return 0;
  int rc = cl_send(cfd, g_out, g_outn, -1, tg_deadline_ms(g_client_ms));
  if (rc) g_n_dropped += g_outn;
  g_outn = 0;
  if (g_stats) {
    uint64_t now = tg_now_ns();
    for (unsigned i = 0; i < g_npend && !rc; i++) st_delivered(g_pend[i][0], g_pend[i][1], g_pend[i][2], now);
    g_npend = 0;
  }
  return rc ? R_CLIENT_GONE : 0;
}

static int out_reply(int cfd, const tg_resp_t *r, const void *tail, size_t tl, int pass) {
  if (pass < 0 && sizeof(*r) + tl <= OUTBUF - g_outn) {
    memcpy(g_out + g_outn, r, sizeof(*r));
    if (tl) memcpy(g_out + g_outn + sizeof(*r), tail, tl);
    g_outn += sizeof(*r) + tl;
    if (g_stats && g_cur.on && g_npend < PEND_MAX) {
      g_pend[g_npend][0] = g_cur.in;
      g_pend[g_npend][1] = g_cur.q;
      g_pend[g_npend++][2] = g_cur.rep;
    }
    return 0;
  }
  int rc = out_flush(cfd);
  if (!rc && pass < 0 && sizeof(*r) + tl <= OUTBUF) return out_reply(cfd, r, tail, tl, -1);
  uint64_t dl = tg_deadline_ms(g_client_ms);
  if (rc || cl_send(cfd, r, sizeof(*r), pass, dl) || cl_send(cfd, tail, tl, -1, dl)) { g_n_dropped += sizeof(*r) + tl; return R_CLIENT_GONE; }
  if (g_stats && g_cur.on) st_delivered(g_cur.in, g_cur.q, g_cur.rep, tg_now_ns());
  return 0;
}
static void room_made(void) {
  pthread_mutex_lock(&g_mx);
  pthread_cond_signal(&g_cv);
  pthread_mutex_unlock(&g_mx);
}
static void consumed(const struct item *it, int signal) {
  if (it->kind == I_UP) {
    atomic_fetch_add(&g_up_out, 1);
    atomic_fetch_add(&g_bytes_out, it->budget);
  }
  atomic_store_explicit(&g_qh, atomic_load_explicit(&g_qh, memory_order_relaxed) + 1, memory_order_release);
  if (signal) room_made();
}

static void replied(void) {
  if (!g_sess_replies++ && g_upsess > 1) say("upstream session %u confirmed: the server answered its first request", g_upsess);
  g_sess_confirmed = 1;
}


static int deliver_one(int cfd, size_t *took) {
  struct item it = g_q[atomic_load_explicit(&g_qh, memory_order_relaxed) % QMAX];
  *took = 0;
  if (it.kind == I_LOCAL) {
    g_cur.on = 0;
    consumed(&it, 1);
    tg_resp_t r = {.status = 1, .resp0 = 0, .resp1 = 0};
    return out_reply(cfd, &r, NULL, 0, -1);
  }
  if (grow(&g_rbuf, &g_rbuf_cap, (size_t)it.cap)) { say("out of memory for a %llu-byte reply", (unsigned long long)it.cap); return R_INTERNAL; }
  tg_req_t q;
  tg_resp_t r;
  size_t tl = 0;
  int pass = -1;
  int rc = tg_take_reply(&g_up, &q, &r, g_rbuf, g_rbuf_cap, &tl, &pass, it.deadline);
  if (rc != 0 && rc != 1) { up_failed(it.cmd, rc); return R_UPSTREAM; }
  if (g_stats) g_cur.in = it.t_in, g_cur.q = it.t_q, g_cur.rep = tg_now_ns(), g_cur.on = 1;
  consumed(&it, 1);
  *took = sizeof(r) + tl;
  if (q.cmd == CMD_MAP_SYSMEM_FD)
    say("MAP_SYSMEM_FD -> status %u, %llu bytes, index %llu", r.status, (unsigned long long)r.resp0, (unsigned long long)r.resp1);
  int refused = tg_conn_state(&g_up, NULL, 0) == TG_CONN_CLOSED;
  if (!refused) replied();

  uint64_t want = r.status ? r.resp0 : q.cmd == CMD_MMIO_READ ? q.arg1 : 0;
  if (tl != want || q.cmd != it.cmd) {
    if (pass >= 0) close(pass);
    say("internal: a reply to cmd %u with a %zu-byte tail where cmd %u and %llu bytes were expected; the client is dropped", q.cmd, tl,
        it.cmd, (unsigned long long)want);
    return R_INTERNAL;
  }
  rc = out_reply(cfd, &r, g_rbuf, tl, pass);
  if (pass >= 0) close(pass);
  return refused ? R_UPSTREAM : rc;
}

static int delivers_after(int c) { return c == R_EOF || c == R_CLIENT_ERR || c == R_VIOLATION; }


static uint8_t g_burst[32 << 10];
static int burst(int cfd) {
  tg_reply_t out[TG_BATCH_N];
  unsigned h = atomic_load_explicit(&g_qh, memory_order_relaxed), t = atomic_load_explicit(&g_qt, memory_order_acquire), m = 0;
  while (h + m != t && m < TG_BATCH_N && g_q[(h + m) % QMAX].kind == I_UP) m++;
  if (!m) return 0;
  int n = tg_take_ready(&g_up, out, m, g_burst, sizeof(g_burst));
  if (n < 0) { up_failed(g_q[h % QMAX].cmd, n); return -R_UPSTREAM; }
  g_n_burst += (unsigned long)n;
  uint64_t t_rep = g_stats ? tg_now_ns() : 0;
  for (int i = 0; i < n; i++) {
    const struct item *it = &g_q[(h + (unsigned)i) % QMAX];
    if (g_stats) g_cur.in = it->t_in, g_cur.q = it->t_q, g_cur.rep = t_rep, g_cur.on = 1;
    uint64_t want = out[i].r.status ? out[i].r.resp0 : out[i].q.cmd == CMD_MMIO_READ ? out[i].q.arg1 : 0;
    if (out[i].q.cmd != it->cmd || out[i].tail_len != want) {
      say("internal: a reply to cmd %u with a %zu-byte tail where cmd %u and %llu bytes were expected; the client is dropped",
          out[i].q.cmd, out[i].tail_len, it->cmd, (unsigned long long)want);
      return -R_INTERNAL;
    }
    consumed(it, 0);
    replied();
    int rc = out_reply(cfd, &out[i].r, out[i].tail, out[i].tail_len, -1);
    if (rc) { room_made(); return -rc; }
  }
  if (n) room_made();
  return n;
}

struct rside { int cfd, kq; };


static void *reply_side(void *arg) {
  struct rside *rs = arg;
  int cfd = rs->cfd, rc = 0;
  int ready = 0;
  uint64_t st_prev[2 * ST_CMDS] = {0}, st_from = g_t_sess, st_next = st_from + g_stats_ms * 1000000u;
  if (g_stats) st_qos(&g_qos_reply);
  for (;;) {
    if (g_stats_ms && tg_now_ns() >= st_next) {
      char what[80];
      snprintf(what, sizeof(what), "client %u, %.0f-%.0f ms", g_session, (double)(st_from - g_t_sess) / 1e6, (double)(tg_now_ns() - g_t_sess) / 1e6);
      st_line(what, st_prev, &g_h_ivl, "");
      st_snap(st_prev);
      memset(&g_h_ivl, 0, sizeof(g_h_ivl));
      st_from = tg_now_ns();
      st_next = st_from + g_stats_ms * 1000000u;
    }
    unsigned h = atomic_load_explicit(&g_qh, memory_order_relaxed), t = atomic_load_explicit(&g_qt, memory_order_acquire);
    int c = atomic_load(&g_c_end);
    if (stop_serving() && !c) c = R_TERM;
    if (h == t || (c && !delivers_after(c))) {
      if ((rc = out_flush(cfd))) break;
      if (c && (h == t || !delivers_after(c))) break;

      struct kevent ev[2];
      struct timespec ts = {.tv_sec = 0, .tv_nsec = TICK_MS * 1000000L};
      int n = kevent(rs->kq, NULL, 0, ev, 2, &ts);
      int up = 0;
      for (int i = 0; i < n; i++) {
        if ((int)ev[i].ident == g_ctl[0]) { char b[64]; while (read(g_ctl[0], b, sizeof(b)) > 0) {} }
        else if ((int)ev[i].ident == g_up_fd) up = 1;
      }
      if (up && atomic_load_explicit(&g_qt, memory_order_acquire) == h) {
        say("the upstream %s while nothing was owed; the client is dropped", n > 0 && (ev[0].flags & EV_EOF) ? "ended" : "sent bytes nobody asked for");
        rc = R_UPSTREAM;
        break;
      }
      ready = up;
      continue;
    }
    const struct item *it = &g_q[h % QMAX];
    if (it->kind == I_UP) {

      int n = ready && h + 1 == t ? 0 : burst(cfd);
      if (n < 0) { rc = -n; break; }
      if (n > 0) { ready = 0; continue; }
      if (!ready) {

        if ((rc = out_flush(cfd))) break;
        uint64_t now = tg_now_ns();
        if (now < it->deadline) {
          uint64_t ms = (it->deadline - now + 999999u) / 1000000u;
          if (ms > 600000) ms = 600000;
          struct timespec ts = {.tv_sec = (time_t)(ms / 1000), .tv_nsec = (long)(ms % 1000) * 1000000L};
          struct kevent ev[2];
          int k = kevent(rs->kq, NULL, 0, ev, 2, &ts), up = 0;
          for (int i = 0; i < k; i++) {
            if ((int)ev[i].ident == g_ctl[0]) { char b[64]; while (read(g_ctl[0], b, sizeof(b)) > 0) {} }
            else if ((int)ev[i].ident == g_up_fd) up = 1;
          }
          ready = up;
          if (up || tg_now_ns() < it->deadline) continue;
        }

      }
      ready = 0;
    }
    size_t took = 0;
    if ((rc = deliver_one(cfd, &took))) break;
  }
  if (rc != R_CLIENT_GONE) { int f = out_flush(cfd); if (!rc) rc = f; }
  atomic_store(&g_r_end, rc ? rc : -1);
  pthread_mutex_lock(&g_mx);
  pthread_cond_signal(&g_cv);
  pthread_mutex_unlock(&g_mx);
  (void)!write(g_wake[1], "r", 1);
  return NULL;
}


static int batch_flush(void) {
  if (!g_bn) return 0;
  unsigned n = g_bn, sent = 0;
  g_bn = 0;
  g_bwire = g_bpay = 0;
  int rc = tg_send_batch(&g_up, g_bq, g_bp, n, &sent, tg_deadline_ms(g_up_ms));
  if (rc == 0) return 0;
  if (rc != TG_E_DEAD) { say("internal: a batch of %u requests refused by the engine (rc %d); nothing of it sent", n, rc); return R_INTERNAL; }
  const tg_req_t *q = &g_bq[sent < n ? sent : n - 1];
  if (sent < n) keep_cut(q, g_bp[sent], q->cmd == CMD_MMIO_WRITE ? q->arg1 : 0);
  up_failed(q->cmd, rc);
  return R_UPSTREAM;
}

static int room(uint64_t budget) {
  for (;;) {
    int r = atomic_load(&g_r_end);
    if (r) return r > 0 ? r : R_INTERNAL;
    if (stop_serving()) return R_TERM;
    uint64_t up = atomic_load(&g_up_in) - atomic_load(&g_up_out), bytes = atomic_load(&g_bytes_in) - atomic_load(&g_bytes_out);
    unsigned used = atomic_load(&g_qt) - atomic_load(&g_qh);
    if (used < QMAX && (!budget || up == 0 || (up < OWED_LIMIT && bytes + budget <= REPLY_BUDGET))) return 0;
    int rc = batch_flush();
    if (rc) return rc;
    struct timespec ts;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ts.tv_sec = tv.tv_sec;
    ts.tv_nsec = (long)tv.tv_usec * 1000L + 10000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_mx);
    pthread_cond_timedwait(&g_cv, &g_mx, &ts);
    pthread_mutex_unlock(&g_mx);
  }
}
static void q_push(uint8_t kind, uint8_t cmd, uint64_t rlen, uint64_t cap, uint64_t budget) {
  unsigned t = atomic_load_explicit(&g_qt, memory_order_relaxed);
  uint64_t deadline = tg_deadline_ms(g_up_ms);
  g_q[t % QMAX] = (struct item){.kind = kind, .cmd = cmd, .rlen = rlen, .cap = cap, .budget = budget, .deadline = deadline,
                                .t_in = g_t_in, .t_q = deadline - g_up_ms * 1000000u};
  if (kind == I_UP) {
    atomic_fetch_add(&g_up_in, 1);
    atomic_fetch_add(&g_bytes_in, budget);
  }
  atomic_store_explicit(&g_qt, t + 1, memory_order_release);
}


static int dispatch(const tg_req_t *q, const uint8_t *payload, uint64_t pay) {
  int rc;
  note_request(q);
  g_sess_forwarded++;
  uint64_t wire = sizeof(tg_req_t) + pay;
  if (wire > TG_BATCH_MAX) {
    if ((rc = batch_flush())) return rc;
    uint64_t sent = 0;
    rc = tg_mmio_write(&g_up, q->bar, q->arg0, payload, pay, &sent, tg_deadline_ms(g_up_ms));
    if (rc == 0) return 0;
    keep_cut(q, payload, pay);
    up_failed(q->cmd, rc);
    return R_UPSTREAM;
  }
  uint64_t cap = 0, budget = 0;
  if (tg_req_answered(q->cmd)) {
    cap = q->cmd == CMD_MMIO_READ && q->arg1 > TG_MAX_ERRMSG ? q->arg1 : TG_MAX_ERRMSG;
    budget = sizeof(tg_resp_t) + cap;
    if (q->cmd == CMD_MAP_SYSMEM_FD) g_sess_dma++;
  }
  if ((rc = room(budget))) return rc;
  if (g_bn == TG_BATCH_N || g_bwire + wire > TG_BATCH_MAX) {
    if ((rc = batch_flush())) return rc;
  }
  g_bq[g_bn] = *q;
  g_bp[g_bn] = NULL;
  if (pay) {
    memcpy(g_bbuf + g_bpay, payload, (size_t)pay);
    g_bp[g_bn] = g_bbuf + g_bpay;
    g_bpay += (size_t)pay;
  }
  g_bn++;
  g_bwire += (size_t)wire;
  if (budget) q_push(I_UP, q->cmd, q->cmd == CMD_MMIO_READ ? q->arg1 : 0, cap, budget);
  return 0;
}


static int answer_unknown(const tg_req_t *q) {
  g_n_unknown++;
  say("command %u is not one server.c handles; answered status 1 here, nothing forwarded", q->cmd);
  int rc = room(0);
  if (rc) return rc;
  q_push(I_LOCAL, q->cmd, 0, 0, 0);
  ctl_wake();
  return 0;
}


static int up_probe(void) { return tg_conn_drain(&g_up, NULL, 0, tg_deadline_ms(200)) != 0; }


static int serve_client(int cfd) {
  static uint8_t buf[CBUF];
  uint8_t hdr[sizeof(tg_req_t)];
  size_t hlen = 0;
  int checked = 0;
  tg_req_t q;
  uint64_t pay = 0;
  uint64_t plen = 0;
  int rc = 0;
  atomic_store(&g_qh, 0);
  atomic_store(&g_qt, 0);
  atomic_store(&g_up_in, 0);
  atomic_store(&g_up_out, 0);
  atomic_store(&g_bytes_in, 0);
  atomic_store(&g_bytes_out, 0);
  atomic_store(&g_c_end, 0);
  atomic_store(&g_r_end, 0);
  g_bn = 0;
  g_bwire = g_bpay = g_outn = 0;
  g_npend = 0;
  g_t_sess = tg_now_ns();
  if (g_stats) {
    for (unsigned i = 0; i < ST_CMDS; i++) atomic_store(&g_st_n[i], 0), atomic_store(&g_st_b[i], 0);
    memset(&g_h_sess, 0, sizeof(g_h_sess));
    memset(&g_h_ivl, 0, sizeof(g_h_ivl));
  }
  { char b[64]; while (read(g_ctl[0], b, sizeof(b)) > 0) {} }
  struct rside rs = {.cfd = cfd, .kq = kqueue()};
  struct kevent ch[2];
  EV_SET(&ch[0], g_up_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
  EV_SET(&ch[1], g_ctl[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
  if (rs.kq < 0 || kevent(rs.kq, ch, 2, NULL, 0, NULL) || kq_watch(cfd, 1)) {
    say("kqueue: %s; dropping the client", strerror(errno));
    if (rs.kq >= 0) close(rs.kq);
    return R_INTERNAL;
  }

  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &old);
  pthread_t rt;
  int made = pthread_create(&rt, NULL, reply_side, &rs);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (made) { say("pthread_create: %s; dropping the client", strerror(made)); close(rs.kq); return R_INTERNAL; }
  for (;;) {
    if (stop_serving()) { rc = R_TERM; break; }
    int r = atomic_load(&g_r_end);
    if (r) { rc = r > 0 ? r : R_INTERNAL; break; }
    struct pollfd pf[2] = {{.fd = cfd, .events = POLLIN}, {.fd = g_wake[0], .events = POLLIN}};
    struct kevent ev[3];
    int n = kevent(g_kq, NULL, 0, ev, 3, NULL);
    if (n < 0) { if (errno == EINTR) continue; say("kevent: %s", strerror(errno)); rc = R_INTERNAL; break; }
    for (int i = 0; i < n; i++) {
      if ((int)ev[i].ident == pf[0].fd) pf[0].revents = POLLIN;
      if ((int)ev[i].ident == pf[1].fd) pf[1].revents = POLLIN;
      if (g_cold_active && (int)ev[i].ident == g_lis) {
        int waiting = accept(g_lis, NULL, NULL);
        if (waiting >= 0) refuse_client(waiting);
      }
    }
    if (pf[1].revents) wake_clear();
    if (!pf[0].revents) continue;
    ssize_t k = recv(cfd, buf, sizeof(buf), 0);
    if (k < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (k <= 0) { rc = k == 0 ? R_EOF : R_CLIENT_ERR; break; }
    if (g_stats) g_t_in = tg_now_ns();
    for (uint8_t *p = buf, *end = buf + k; p < end && !rc;) {
      if (stop_serving()) { rc = R_TERM; break; }
      if (!checked) {
        size_t take = sizeof(hdr) - hlen < (size_t)(end - p) ? sizeof(hdr) - hlen : (size_t)(end - p);
        memcpy(hdr + hlen, p, take);
        hlen += take;
        p += take;
        if (hlen < sizeof(hdr)) break;
        memcpy(&q, hdr, sizeof(q));
        const char *why;
        int v = tg_req_check(&q, &pay, &why);
        if (g_readonly && !tg_cmd_readonly(q.cmd)) {
          say("readonly: command %u (bar %u arg0 %#llx arg1 %#llx) is not a read; dropping the client, nothing of it forwarded",
              q.cmd, q.bar, (unsigned long long)q.arg0, (unsigned long long)q.arg1);
          g_n_refused++;
          rc = R_VIOLATION;
          break;
        }
        if (v == TG_REFUSE) {
          say("refusing a request (cmd %u bar %u arg0 %#llx arg1 %#llx): %s; dropping the client, nothing of it forwarded",
              q.cmd, q.bar, (unsigned long long)q.arg0, (unsigned long long)q.arg1, why);
          g_n_refused++;
          rc = R_VIOLATION;
          break;
        }
        hlen = 0;
        if (v == TG_UNKNOWN) { rc = answer_unknown(&q); continue; }
        checked = 1;
        plen = 0;
      }

      size_t avail = (size_t)(end - p);
      if (plen == 0 && avail >= pay) {
        checked = 0;
        rc = dispatch(&q, p, pay);
        p += pay;
        continue;
      }
      if (grow(&g_msg, &g_msg_cap, (size_t)pay)) { say("out of memory for a %llu-byte payload; dropping the client", (unsigned long long)pay); rc = R_INTERNAL; break; }
      size_t take = pay - plen < (uint64_t)avail ? (size_t)(pay - plen) : avail;
      memcpy(g_msg + plen, p, take);
      plen += take;
      p += take;
      if (plen == pay) { checked = 0; rc = dispatch(&q, g_msg, pay); }
    }
    if (!rc) rc = batch_flush();
    if (rc) break;
  }
  if ((hlen || checked) && (rc == R_EOF || rc == R_CLIENT_ERR || rc == R_TERM)) {
    g_n_cut++;
    say("client cut a message after %llu of %llu bytes; dropped, nothing of it was forwarded",
        (unsigned long long)(checked ? sizeof(hdr) + plen : hlen), (unsigned long long)(checked ? sizeof(hdr) + pay : sizeof(hdr)));
  }


  if (delivers_after(rc)) {
    int f = batch_flush();
    if (f) rc = f;
  }
  atomic_store(&g_c_end, rc);
  ctl_wake();
  pthread_join(rt, NULL);
  close(rs.kq);
  int r = atomic_load(&g_r_end);
  if (r == R_UPSTREAM || r == R_INTERNAL) rc = r;
  else if (r == R_CLIENT_GONE && delivers_after(rc) && atomic_load(&g_qt) != atomic_load(&g_qh))
    say("client %u: the replies owed to it after its %s were not delivered (it is gone); the drain drops them", g_session, reason_name(rc));
  return rc;
}


#define TERM_RETRY_MS 250
#define TERM_DRAIN_MS 2000
#define TERM_CLEAR_MS 1000
static uint64_t capped(uint64_t ms, uint64_t cap) { return g_term && g_wedged && ms > cap ? cap : ms; }
static int rescue(uint8_t cmd, uint64_t val, uint64_t *out, double *ms, uint64_t call_ms) {
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = 0, .arg0 = TG_PCI_COMMAND, .arg1 = 2, .arg2 = val};
  tg_resp_t r;
  uint64_t t0 = tg_now_ns();
  int rc = tg_rescue_call(&g_up, &q, &r, tg_deadline_ms(capped(call_ms, TERM_CLEAR_MS)));
  *ms = ms_since(t0);
  if ((rc == 0 || rc == 1) && tg_conn_state(&g_up, NULL, 0) != TG_CONN_CLOSED) { g_sess_replies++; g_sess_confirmed = 1; }
  if (out) *out = r.resp0;
  return rc;
}

static int rescue_failed(const char *step, int rc, double ms, char *why, size_t n, int *retry) {
  char cause[256];
  int st = tg_conn_state(&g_up, cause, sizeof(cause));
  if (st == TG_CONN_CLOSED) upstream_gone("during the clear");
  tg_progress_t p;
  *retry = tg_conn_progress(&g_up, &p) == 0 && p.drainable;
  if (rc == 1) snprintf(why, n, "%s PCI_COMMAND: the server answered status 1 after %.1f ms", step, ms);
  else snprintf(why, n, "%s PCI_COMMAND failed after %.1f ms (rc %d, %s%s%s)", step, ms, rc, tg_conn_state_name(st), *cause ? ": " : "", cause);
  say("clear: %s", why);
  return -1;
}


static int clear_bm(char *why, size_t n, int *retry, uint64_t first_ms) {
  uint64_t before = 0, after = 0;
  double m1, m2 = 0, m3;
  int rc = rescue(CMD_CFG_READ, 0, &before, &m1, first_ms ? first_ms : g_clear_ms);
  if (rc) return rescue_failed("reading", rc, m1, why, n, retry);
  if (before == 0xffff) {
    snprintf(why, n, "PCI_COMMAND reads 0xffff after %.1f ms: the card does not answer config reads; nothing written", m1);
    say("clear: %s", why);
    *retry = 1;
    return -1;
  }
  uint64_t w = before & ~(uint64_t)TG_PCI_COMMAND_MASTER;
  rc = rescue(CMD_CFG_WRITE, w, NULL, &m2, g_clear_ms);
  if (rc) return rescue_failed("writing", rc, m2, why, n, retry);
  rc = rescue(CMD_CFG_READ, 0, &after, &m3, g_clear_ms);
  if (rc) return rescue_failed("reading back", rc, m3, why, n, retry);
  if (after == 0xffff || (after & TG_PCI_COMMAND_MASTER)) {
    snprintf(why, n, "PCI_COMMAND read 0x%04llx (%.1f ms), wrote 0x%04llx (%.1f ms), read back 0x%04llx: bit 2 still set",
             (unsigned long long)before, m1, (unsigned long long)w, m2, (unsigned long long)after);
    say("clear: %s", why);
    *retry = 1;
    return -1;
  }
  say("clear: PCI_COMMAND read 0x%04llx (%.1f ms), wrote 0x%04llx (%.1f ms), read back 0x%04llx (%.1f ms): bus master off",
      (unsigned long long)before, m1, (unsigned long long)w, m2, (unsigned long long)after, m3);
  return 0;
}


static int settle(char *why, size_t n, int *retry) {
  tg_progress_t p;
  *retry = 1;
  if (tg_conn_progress(&g_up, &p)) { snprintf(why, n, "the connection is busy (cannot happen: one thread)"); return -1; }
  if (p.state == TG_CONN_CLOSED) upstream_gone("before the drain");

  if (p.owed || p.send_partial || p.recv_have) {
    if (!p.drainable) {
      char cause[256];
      tg_conn_state(&g_up, cause, sizeof(cause));
      snprintf(why, n, "the upstream stream cannot be drained (%s: %s)", tg_conn_state_name(p.state), cause);
      *retry = 0;
      return -1;
    }
    const void *pl = NULL;
    uint64_t pln = 0;
    if (p.send_partial && p.send_payload_left) {
      if (!g_cut || g_cut_req.cmd != p.send_req.cmd || g_cut_req.bar != p.send_req.bar || g_cut_req.arg0 != p.send_req.arg0 ||
          g_cut_len != p.send_req.arg1) {
        snprintf(why, n, "the upstream stream cannot be drained: the payload of the cut cmd %u request is not at hand", p.send_req.cmd);
        *retry = 0;
        return -1;
      }
      pl = g_cut;
      pln = g_cut_len;
    }
    uint64_t t0 = tg_now_ns();
    if (p.send_partial)
      say("drain: finishing a cut cmd %u request (%llu of %llu bytes still to go), then %u replies owed", p.send_req.cmd,
          (unsigned long long)p.send_left, (unsigned long long)(sizeof(tg_req_t) + (p.send_req.cmd == CMD_MMIO_WRITE ? p.send_req.arg1 : 0)), p.owed);
    else
      say("drain: %u replies owed%s", p.owed, p.recv_have ? ", one partly read" : "");
    int rc = tg_conn_drain(&g_up, pl, pln, tg_deadline_ms(capped(g_drain_ms, TERM_DRAIN_MS)));
    if (rc) {
      char cause[256];
      int st = tg_conn_state(&g_up, cause, sizeof(cause));
      if (st == TG_CONN_CLOSED) upstream_gone("during the drain");
      tg_progress_t q;
      *retry = tg_conn_progress(&g_up, &q) == 0 && q.drainable;
      snprintf(why, n, "the drain did not finish in %.1f ms (rc %d, %s%s%s)", ms_since(t0), rc, tg_conn_state_name(st), *cause ? ": " : "", cause);
      say("drain: %s", why);
      return -1;
    }
    say("drain: done in %.1f ms, every owed reply read and dropped", ms_since(t0));
    free(g_cut);
    g_cut = NULL;
    g_cut_len = 0;
  } else {

    if (tg_conn_drain(&g_up, NULL, 0, tg_deadline_ms(200))) {
      char cause[256];
      int st = tg_conn_state(&g_up, cause, sizeof(cause));
      if (st == TG_CONN_CLOSED) upstream_gone("before the clear");
      snprintf(why, n, "the upstream stream cannot be drained (%s: %s)", tg_conn_state_name(st), cause);
      *retry = 0;
      return -1;
    }
    say("drain: nothing owed, nothing partly sent");
  }
  if (g_readonly) { say("clear: readonly: none (it would be a write; no DMA can be mapped in this mode)"); return 0; }
  return clear_bm(why, n, retry, 0);
}

static void finish_term(void) __attribute__((noreturn));
static void finish_term(void) {
  if (g_dirty) {
    say("%s: bus master off and read back, but the card was NOT confirmed cold: no cold helper has exited 0 since the last "
        "session (or since icudad started); closing the upstream and exiting 4", signame(g_term));
    if (g_listen_path) unlink(g_listen_path);
    close(g_up_fd);
    exit(4);
  }
  say("%s: %s; closing the upstream and exiting 0", signame(g_term),
      g_readonly ? "readonly: nothing was written, no DMA can be mapped, so closing is safe" : "bus master off and read back");
  if (g_listen_path) unlink(g_listen_path);
  close(g_up_fd);
  exit(0);
}


static int unserved_probe_only(void) { return !g_sess_confirmed && g_sess_replies == 0 && g_sess_forwarded == 0 && g_sess_dma == 0; }
static void finish_unserved(void) __attribute__((noreturn));
static void finish_unserved(void) {
  say("%s: upstream session %u was never served (no reply on it) and carries nothing but icudad's own CFG_READ: no client's "
      "request, no DMA. Closing it is safe, but no clear was verified on it: exiting 3", signame(g_term), g_upsess);
  if (g_listen_path) unlink(g_listen_path);
  close(g_up_fd);
  _exit(3);
}


static void confirm_session(const char *when) {
  char why[512];
  int retry = 1;
  uint64_t t0 = tg_now_ns();
  say("upstream session %u: confirming it (%s) with a clear before any client; the first read may wait %llu ms (ICUDAD_CONFIRM_MS)",
      g_upsess, when, (unsigned long long)g_confirm_ms);
  g_confirming = 1;
  if (clear_bm(why, sizeof(why), &retry, g_confirm_ms) == 0) {
    g_confirming = 0;
    say("upstream session %u confirmed in %.1f ms: the server is serving it, bus master read back off", g_upsess, ms_since(t0));
    return;
  }
  char w[700];
  snprintf(w, sizeof(w), "upstream session %u not confirmed (%s): %s", g_upsess, when,
           g_sess_replies ? why : "the server has not answered it: it is serving another process (one client at a time, server.c:274), "
                                 "still tearing down the last session, or stuck");
  wedged(w, retry);
  g_confirming = 0;
}


static void after_clear(void) {
  if (g_term && !g_cold_due) finish_term();
  char why[256];
  int st = tg_conn_state(&g_up, why, sizeof(why));
  if (g_term && g_cold_due) {

    if (st != TG_CONN_OK) tg_conn_init(&g_up, g_up_fd);
    return;
  }
  if (g_sess_dma) {
    int err = 0, nfd = tg_connect_try(g_upath, g_real_ok, &err);
    if (nfd < 0 && g_sess_dma < g_defer_max) {
      say("not recycling upstream session %u yet (%lu MAP_SYSMEM_FD on it): connecting the next session first was refused (%s): "
          "another process, or a connection it left, holds the server's one queue slot (server.c:268) and would be served the "
          "moment this session closed. Kept, bus mastering read back off; tried again after the next client (forced past %lu "
          "MAP_SYSMEM_FD, ICUDAD_RECYCLE_DEFER_MAX)", g_upsess, g_sess_dma, strerror(err), g_defer_max);
      if (st != TG_CONN_OK) {
        say("upstream was latched %s (%s); drained, cleared and read back in step: re-wrapping the same connection", tg_conn_state_name(st), why);
        tg_conn_init(&g_up, g_up_fd);
      }
      return;
    }
    say("recycling the upstream session %u after a verified clear: %lu MAP_SYSMEM_FD forwarded on it, which server.c and "
        "the dext release only when it ends (server.c:175-182, TinyGPUDriverUserClient.cpp:78-97); closing it%s",
        g_upsess, g_sess_dma, nfd >= 0 ? ", the next session already connected" : " and connecting again");
    close(g_up_fd);
    g_up_fd = -1;
    uint64_t t0 = tg_now_ns();
    if (nfd >= 0) {
      tg_conn_init(&g_up, nfd);
      g_up_fd = nfd;
      g_sess_dma = 0;
      g_sess_replies = 0;
      g_sess_confirmed = 0;
      g_sess_forwarded = 0;
      g_upsess++;
      say("upstream session %u: connected before session %u closed, so it held the server's one queue slot: no other process "
          "can be served between the two", g_upsess, g_upsess - 1);
    } else {
      say("upstream session %u had %lu MAP_SYSMEM_FD, at ICUDAD_RECYCLE_DEFER_MAX (%lu), and the next session's connect is still "
          "refused (%s): recycling anyway. Another process may be served before icudad's next session (the recycle race: "
          "docs/roadmap.md)", g_upsess, g_sess_dma, g_defer_max, strerror(err));
      uint64_t deadline = tg_deadline_ms(g_reconnect_ms), delay = 10;
      while (up_connect()) {
        if (tg_now_ns() >= deadline) {
          say("upstream lost: could not connect again within %llu ms after closing a session whose bus mastering was read back off; "
              "icudad holds nothing now. Exiting 1", (unsigned long long)g_reconnect_ms);
          if (g_listen_path) unlink(g_listen_path);
          _exit(1);
        }
        usleep((useconds_t)(delay * 1000));
        if (delay < 500) delay *= 2;
      }
      g_upsess++;
      say("upstream session %u: connect() returned in %.1f ms, queued, unconfirmed: server.c serves one client at a time "
          "(server.c:274) and another process may be ahead of icudad", g_upsess, ms_since(t0));
    }
    confirm_session("after a recycle");
  } else if (st != TG_CONN_OK) {
    say("upstream was latched %s (%s); drained, cleared and read back in step, no DMA mapped: re-wrapping the same connection",
        tg_conn_state_name(st), why);
    tg_conn_init(&g_up, g_up_fd);
  }
}


static void wedged_wait(uint64_t ms) {
  uint64_t deadline = tg_deadline_ms(ms);
  static int told;
  for (;;) {
    if (g_term && !told) {
      told = 1;
      if (g_readonly) finish_term();
      if (unserved_probe_only()) finish_unserved();
      say("WEDGED: %s received, not exiting: exiting would close the upstream with bus mastering possibly on (the dext bug). "
          "Retrying now, then every %d ms, each drain and clear call capped (%d / %d ms); icudad exits by itself once a retry "
          "reads bit 2 back clear. SIGKILL leaves the card to the one-shot clear", signame(g_term), TERM_RETRY_MS, TERM_DRAIN_MS, TERM_CLEAR_MS);
      return;
    }
    uint64_t now = tg_now_ns();
    if (now >= deadline) return;
    uint64_t left = (deadline - now + 999999u) / 1000000u;
    struct pollfd pf[2] = {{.fd = g_lis, .events = POLLIN}, {.fd = g_wake[0], .events = POLLIN}};
    int n = poll(pf, 2, left > 600000 ? 600000 : (int)left);
    if (n <= 0) continue;
    if (pf[1].revents) wake_clear();
    if (pf[0].revents) {
      int cfd = accept(g_lis, NULL, NULL);
      if (cfd >= 0) refuse_client(cfd);
      else if (errno != EINTR && errno != ECONNABORTED) usleep(100000);
    }
  }
}

static void wedged(const char *why, int retry) {
  g_wedged = 1;
  uint64_t t0 = tg_now_ns(), delay = g_retry_ms;
  say("WEDGED: %s. The upstream connection stays OPEN: closing it while bus mastering may be on is the dext bug "
      "(design.zh-TW.md, decided 2). New clients are refused. %s", why,
      retry ? "Retrying the drain and the clear with backoff." : "This stream allows no retry; icudad holds it until an operator acts (see icudad.c, WEDGED).");
  for (unsigned attempt = 1;; attempt++) {
    if (!retry) {
      wedged_wait(delay);
      say("WEDGED: still, for %.0f s: %s; holding the upstream open, refusing clients", ms_since(t0) / 1000.0, why);
      delay = delay * 2 > g_retry_max_ms ? g_retry_max_ms : delay * 2;
      continue;
    }
    if (g_term && delay > TERM_RETRY_MS) delay = TERM_RETRY_MS;
    say("WEDGED: attempt %u in %llu ms", attempt, (unsigned long long)delay);
    wedged_wait(delay);
    char w[512];


    int cut = 0;
    if (!g_term) {
      wake_clear();
      if (!g_term) { tg_conn_set_cut(&g_up, g_wake[0]); cut = 1; }
    }
    uint64_t ta = tg_now_ns();
    int ok = settle(w, sizeof(w), &retry) == 0;
    tg_conn_set_cut(&g_up, -1);
    if (ok) {
      say("WEDGED -> recovered on attempt %u after %.1f s: bus mastering read back off", attempt, ms_since(t0) / 1000.0);
      g_wedged = 0;
      after_clear();
      return;
    }
    say("WEDGED: attempt %u failed: %s", attempt, w);
    if (cut && g_term) say("WEDGED: %s cut attempt %u short after %.1f ms; the next attempt starts now, capped", signame(g_term), attempt, ms_since(ta));
    delay = g_term ? TERM_RETRY_MS : delay * 2 > g_retry_max_ms ? g_retry_max_ms : delay * 2;
  }
}


static void teardown(const char *who) {
  uint64_t t0 = tg_now_ns();
  char why[512];
  int retry;
  if (settle(why, sizeof(why), &retry)) wedged(why, retry);
  else after_clear();
  say("teardown of %s done in %.1f ms; %s", who, ms_since(t0),
      g_cold_due ? "running the cold helper before the next client" : g_dirty ? "the card is not confirmed cold, so no client yet" : "accepting the next client");
}


struct cold_watch { pid_t pid; int fd, status, reaped, killed, unreaped; uint64_t deadline; _Atomic uint64_t session_ended; };
static void *cold_reaper(void *arg) {
  pid_t pid = (pid_t)(intptr_t)arg;
  int st;
  pid_t r;
  do r = waitpid(pid, &st, 0); while (r < 0 && errno == EINTR);
  int wait_err = r < 0 ? errno : 0;
  if (r == pid) say("previous cold helper %d reaped", (int)pid);
  else say("previous cold helper %d waitpid failed: %s", (int)pid, strerror(wait_err));
  int expected = -(int)pid;

  int next = r == pid || (r < 0 && wait_err == ECHILD) ? 0 : (int)pid;
  atomic_compare_exchange_strong(&g_cold_unreaped, &expected, next);
  return NULL;
}
static void kill_cold(struct cold_watch *w) {
  w->killed = 1;
  if (kill(w->pid, SIGKILL) && errno != ESRCH) say("cold helper SIGKILL failed: %s", strerror(errno));
  shutdown(w->fd, SHUT_RDWR);
  uint64_t reap_deadline = tg_deadline_ms(1500);
  pid_t r;
  int wait_err = 0;
  do {
    r = waitpid(w->pid, &w->status, WNOHANG);
    wait_err = r < 0 ? errno : 0;
    if (r == w->pid || (r < 0 && wait_err != EINTR)) break;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L}; nanosleep(&ts, NULL);
  } while (tg_now_ns() < reap_deadline);
  w->reaped = r == w->pid;
  w->unreaped = r != w->pid && !(r < 0 && wait_err == ECHILD);
  if (w->unreaped) say("cold helper did not reap within 1500 ms; clear will still run");
  else if (!w->reaped) say("cold helper could not be reaped: %s", strerror(wait_err));
}
static void *watch_cold(void *arg) {
  struct cold_watch *w = arg;
  for (;;) {
    pid_t r = waitpid(w->pid, &w->status, WNOHANG);
    if (r == w->pid) { w->reaped = 1; return NULL; }
    if (r < 0 && errno != EINTR) {
      int wait_err = errno;
      say("cold helper waitpid: %s", strerror(wait_err));
      w->unreaped = wait_err != ECHILD;
      shutdown(w->fd, SHUT_RDWR);
      return NULL;
    }
    uint64_t now = tg_now_ns(), ended = atomic_load(&w->session_ended);
    if (now >= w->deadline || (ended && now - ended >= 500000000ull)) {
      say("cold helper %d exceeded its hard deadline: SIGKILL, then reap", (int)w->pid);
      kill_cold(w);
      return NULL;
    }
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
    nanosleep(&ts, NULL);
  }
}
extern char **environ;
static int cold_after_client(void) {
  int previous = atomic_load(&g_cold_unreaped);
  if (previous > 0) {
    int st; pid_t r = waitpid(previous, &st, WNOHANG);
    if (r == previous || (r < 0 && errno == ECHILD)) atomic_compare_exchange_strong(&g_cold_unreaped, &previous, 0);
  }
  if (atomic_load(&g_cold_unreaped)) {
    say("previous cold helper is still unreaped; no new helper, card cold not confirmed");
    return -1;
  }
  int sp[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) { say("cold helper: socketpair: %s", strerror(errno)); return -1; }

  int a = fcntl(sp[0], F_DUPFD_CLOEXEC, 11);
  int b = a >= 0 ? fcntl(sp[1], F_DUPFD_CLOEXEC, 11) : -1;
  int fd_err = errno;
  close(sp[0]); close(sp[1]);
  if (a < 0 || b < 0) { if (a >= 0) close(a); say("cold helper: duplicating socketpair: %s", strerror(fd_err)); return -1; }
  sp[0] = a; sp[1] = b;

  posix_spawn_file_actions_t fa;
  posix_spawnattr_t attr;
  int err = posix_spawn_file_actions_init(&fa);
  if (err) { close(sp[0]); close(sp[1]); say("cold helper spawn actions: %s", strerror(err)); return -1; }
  err = posix_spawnattr_init(&attr);
  if (err) { posix_spawn_file_actions_destroy(&fa); close(sp[0]); close(sp[1]); say("cold helper spawn attributes: %s", strerror(err)); return -1; }
  err = posix_spawn_file_actions_addclose(&fa, sp[0]);
  if (!err) err = posix_spawn_file_actions_adddup2(&fa, sp[1], 10);
  if (!err) err = posix_spawn_file_actions_addclose(&fa, sp[1]);
  if (!err) err = posix_spawn_file_actions_addinherit_np(&fa, 1);
  if (!err) err = posix_spawn_file_actions_addinherit_np(&fa, 2);
  sigset_t empty, all;
  sigemptyset(&empty); sigfillset(&all);
  if (!err) err = posix_spawnattr_setsigmask(&attr, &empty);
  if (!err) err = posix_spawnattr_setsigdefault(&attr, &all);
  if (!err) err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
  char *args[] = {(char *)g_cold_helper, "--fd", "10", NULL};
  pid_t pid;
  if (!err) err = posix_spawn(&pid, g_cold_helper, &fa, &attr, args, environ);
  posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&attr);
  close(sp[1]);
  if (err) { close(sp[0]); say("cold helper could not start: %s", strerror(err)); return -1; }
  say("cold helper %d started on its private session; deadline %llu ms", (int)pid, (unsigned long long)g_cold_ms);
  g_cold_active = 1;
  struct cold_watch w = {.pid = pid, .fd = sp[0], .deadline = tg_deadline_ms(g_cold_ms)};
  pthread_t thread;
  sigset_t old;
  pthread_sigmask(SIG_BLOCK, &all, &old);
  int made = pthread_create(&thread, NULL, watch_cold, &w);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (made) {
    say("cold helper monitor could not start: %s; killing child", strerror(made));
    kill_cold(&w);
  } else {
    client_socket(sp[0]); tg_sockbuf(sp[0]);
    int watching = kq_watch(g_lis, 1) == 0;
    int why = R_INTERNAL;
    if (watching) why = serve_client(sp[0]);
    else { say("cold helper: cannot watch waiting clients: %s; aborting helper", strerror(errno)); shutdown(sp[0], SHUT_RDWR); }
    atomic_store(&w.session_ended, tg_now_ns());
    say("cold helper session ended (%s)", reason_name(why));
    pthread_join(thread, NULL);
    if (watching) kq_watch(g_lis, 0);
    g_cold_active = 0;
  }
  close(sp[0]);
  if (w.unreaped) {
    atomic_store(&g_cold_unreaped, -(int)pid);
    pthread_t reaper;
    sigset_t before;
    pthread_sigmask(SIG_BLOCK, &all, &before);
    int rc = pthread_create(&reaper, NULL, cold_reaper, (void *)(intptr_t)pid);
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (rc) { atomic_store(&g_cold_unreaped, (int)pid); say("cold helper deferred reaper: %s", strerror(rc)); }
    else pthread_detach(reaper);
  }
  int cold = w.reaped && !w.killed && WIFEXITED(w.status) && WEXITSTATUS(w.status) == 0;
  if (cold)
    say("cold helper exited 0: card reported cold");
  else if (w.reaped && WIFSIGNALED(w.status))
    say("cold helper failed or timed out (signal %d); card cold not confirmed", WTERMSIG(w.status));
  else say("cold helper failed or timed out; card cold not confirmed");
  if (cold) g_dirty = 0;
  g_cold_active = 0;
  g_cold_due = 0;
  teardown("the cold helper");
  return cold ? 0 : -1;
}

static void cold_wait(uint64_t ms) {
  uint64_t deadline = tg_deadline_ms(ms);
  while (!g_term) {
    uint64_t now = tg_now_ns();
    if (now >= deadline) return;
    uint64_t left = (deadline - now + 999999u) / 1000000u;
    struct pollfd pf[2] = {{.fd = g_lis, .events = POLLIN}, {.fd = g_wake[0], .events = POLLIN}};
    int n = poll(pf, 2, left > 600000 ? 600000 : (int)left);
    if (n <= 0) continue;
    if (pf[1].revents) wake_clear();
    if (pf[0].revents) {
      int cfd = accept(g_lis, NULL, NULL);
      if (cfd >= 0) refuse_client(cfd);
      else if (errno != EINTR && errno != ECONNABORTED) usleep(100000);
    }
  }
}

static void cold_gate(void) {
  uint64_t t0 = tg_now_ns(), delay = g_retry_ms;
  for (unsigned attempt = 1;; attempt++) {
    if (cold_after_client() == 0) {
      if (attempt > 1) say("NOT COLD -> cold on attempt %u after %.1f s: accepting clients again", attempt, ms_since(t0) / 1000.0);
      return;
    }
    if (g_term) return;
    say("NOT COLD: the cold helper did not confirm the card cold (attempt %u, for %.0f s). New clients are refused until a "
        "helper exits 0. Retrying it in %llu ms", attempt, ms_since(t0) / 1000.0, (unsigned long long)delay);
    cold_wait(delay);
    if (g_term) return;
    delay = delay * 2 > g_retry_max_ms ? g_retry_max_ms : delay * 2;
  }
}


static uint64_t env_ms(const char *name, uint64_t def) {
  const char *v = getenv(name);
  if (!v || !*v) return def;
  char *end;
  errno = 0;
  unsigned long long x = strtoull(v, &end, 10);
  if (errno || *end || x < 1 || x > 86400000ull) {
    say("%s=%s: want a whole number of milliseconds from 1 to 86400000", name, v);
    exit(2);
  }
  return (uint64_t)x;
}
static void usage(void) {
  fprintf(stderr, "usage: icudad [--readonly | --card [--confirm-start]] --listen PATH --upstream PATH   (or ICUDAD_LISTEN / ICUDAD_UPSTREAM)\n"
                  "  the real server's socket as upstream: --readonly with " TG_REAL_READONLY_ENV "=1, or --card with " TG_REAL_CARD_ENV "=1\n"
                  "  deadlines (ms, from the environment): ICUDAD_UP_TIMEOUT_MS ICUDAD_DRAIN_MS ICUDAD_CLEAR_MS ICUDAD_CLIENT_MS\n"
                  "  ICUDAD_RETRY_MS ICUDAD_RETRY_MAX_MS ICUDAD_RECONNECT_MS ICUDAD_CONFIRM_MS; ICUDAD_RECYCLE_DEFER_MAX (a count)\n"
                  "  --confirm-start: the first session is confirmed by a clear before any client (as after a recycle)\n"
                  "  --cold-helper PATH: at start (it implies --confirm-start) and after each client, run this helper; until one exits 0,\n"
                  "    clients are refused and it is retried with backoff (ICUDAD_RETRY_MS, ICUDAD_RETRY_MAX_MS); a stop meanwhile exits 4\n"
                  "  ICUDAD_COLD_MS: helper deadline in ms (default 45000, maximum 60000)\n"
                  "  ICUDAD_STATS=1: a statistics line per client (requests by command, reply times); ICUDAD_STATS_MS=N: also per N ms\n");
  exit(2);
}

int main(int argc, char **argv) {
  const char *lpath = getenv("ICUDAD_LISTEN"), *upath = getenv("ICUDAD_UPSTREAM");
  pid_t supervisor = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--listen") && i + 1 < argc) lpath = argv[++i];
    else if (!strcmp(argv[i], "--upstream") && i + 1 < argc) upath = argv[++i];
    else if (!strcmp(argv[i], "--readonly")) g_readonly = 1;
    else if (!strcmp(argv[i], "--card")) g_card = 1;
    else if (!strcmp(argv[i], "--confirm-start")) g_confirm_start = 1;
    else if (!strcmp(argv[i], "--cold-helper") && i + 1 < argc) g_cold_helper = argv[++i];
    else if (!strcmp(argv[i], "--supervisor-pid") && i + 1 < argc) {
      char *end;
      errno = 0;
      long n = strtol(argv[++i], &end, 10);
      if (errno || *end || n <= 1 || n > INT_MAX) usage();
      supervisor = (pid_t)n;
    }
    else usage();
  }
  if (!lpath || !*lpath || !upath || !*upath) usage();
  if (g_readonly && g_card) { say("refusing: --readonly and --card together (one mode, one opt-in)"); return 2; }
  if (g_readonly && g_confirm_start) { say("refusing: --confirm-start writes (it is a clear); --readonly never does"); return 2; }
  if (g_cold_helper && (g_readonly || *g_cold_helper != '/' || access(g_cold_helper, X_OK))) {
    say("refusing: --cold-helper needs an executable absolute path and a writable session"); return 2;
  }
  if (g_cold_helper) {
    g_cold_ms = env_ms("ICUDAD_COLD_MS", g_cold_ms);
    if (g_cold_ms > 60000) { say("ICUDAD_COLD_MS must not exceed 60000"); return 2; }
    g_confirm_start = 1;
    g_dirty = 1;
  }
  g_up_ms = env_ms("ICUDAD_UP_TIMEOUT_MS", g_up_ms);
  g_drain_ms = env_ms("ICUDAD_DRAIN_MS", g_drain_ms);
  g_clear_ms = env_ms("ICUDAD_CLEAR_MS", g_clear_ms);
  g_client_ms = env_ms("ICUDAD_CLIENT_MS", g_client_ms);
  g_retry_ms = env_ms("ICUDAD_RETRY_MS", g_retry_ms);
  g_retry_max_ms = env_ms("ICUDAD_RETRY_MAX_MS", g_retry_max_ms);
  g_reconnect_ms = env_ms("ICUDAD_RECONNECT_MS", g_reconnect_ms);
  const char *st = getenv("ICUDAD_STATS");
  g_stats = st && !strcmp(st, "1");
  if (g_stats && getenv("ICUDAD_STATS_MS")) g_stats_ms = env_ms("ICUDAD_STATS_MS", 1000);
  g_confirm_ms = env_ms("ICUDAD_CONFIRM_MS", g_confirm_ms);
  g_defer_max = (unsigned long)env_ms("ICUDAD_RECYCLE_DEFER_MAX", g_defer_max);
  if (g_retry_max_ms < g_retry_ms) g_retry_max_ms = g_retry_ms;


  int up_real = tg_is_real_socket(upath);
  g_real_ok = up_real && (tg_real_readonly_ok(g_readonly) || tg_real_card_ok(g_card));
  if ((up_real && !g_real_ok) || tg_is_real_socket(lpath)) {
    say("refusing: %s is the real TinyGPU server's socket; iCuda never touches it%s",
        tg_is_real_socket(lpath) ? lpath : upath,
        tg_is_real_socket(lpath) ? "" : " (only --readonly with " TG_REAL_READONLY_ENV "=1, or --card with " TG_REAL_CARD_ENV "=1, may use it as upstream)");
    return 2;
  }
  g_upath = upath;
  signal(SIGPIPE, SIG_IGN);
  if (pipe(g_wake) || pipe(g_ctl)) { say("pipe: %s", strerror(errno)); return 1; }
  for (int k = 0; k < 2; k++) {
    fcntl(g_wake[k], F_SETFL, fcntl(g_wake[k], F_GETFL) | O_NONBLOCK);
    fcntl(g_wake[k], F_SETFD, FD_CLOEXEC);
    fcntl(g_ctl[k], F_SETFL, fcntl(g_ctl[k], F_GETFL) | O_NONBLOCK);
    fcntl(g_ctl[k], F_SETFD, FD_CLOEXEC);
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  for (size_t k = 0; k < sizeof(TERM_SIGS) / sizeof(TERM_SIGS[0]); k++) sigaction(TERM_SIGS[k], &sa, NULL);
  sa.sa_handler = NULL;
  sa.sa_sigaction = on_trap_sys;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGTRAP, &sa, NULL);
  sigaction(SIGSYS, &sa, NULL);
  if (supervisor && start_supervisor_watch(supervisor)) {
    say("cannot watch supervisor %d: refusing to connect upstream", (int)supervisor);
    return 1;
  }
  if (g_real_ok && g_readonly) say("readonly: upstream %s is the real server's socket; allowed by --readonly and " TG_REAL_READONLY_ENV "=1", upath);
  if (g_real_ok && g_card)
    say("card: upstream %s is the real server's socket; allowed by --card and " TG_REAL_CARD_ENV "=1: the full protocol is "
        "forwarded (bus mastering, DMA), and every client's end is drained, cleared and read back", upath);
  if ((g_kq = kqueue()) < 0 || fcntl(g_kq, F_SETFD, FD_CLOEXEC) || kq_watch(g_wake[0], 1)) { say("kqueue: %s", strerror(errno)); return 1; }
  if (g_term) { say("stop requested before connecting upstream"); return 1; }
  if (up_connect()) return 1;

  if ((g_lis = tg_listen(lpath, 16)) < 0) return 1;
  fcntl(g_lis, F_SETFD, FD_CLOEXEC);
  g_listen_path = lpath;
  say("listening on %s, upstream %s%s; deadlines: call %llu ms, drain %llu ms, clear %llu ms, client %llu ms", lpath, upath,
      g_readonly ? " (readonly: CFG_READ, MAP_BAR, MMIO_READ only)" : "", (unsigned long long)g_up_ms, (unsigned long long)g_drain_ms,
      (unsigned long long)g_clear_ms, (unsigned long long)g_client_ms);
  if (g_confirm_start) confirm_session(g_cold_helper ? "at start, --confirm-start (implied by --cold-helper)" : "at start, --confirm-start");
  if (g_dirty) say("running the cold helper at start, before the first client: icudad cannot know what the card holds");

  for (;;) {
    if (g_term) {
      if (g_readonly) finish_term();
      say("%s with no client connected: clearing bus mastering before exiting", signame(g_term));
      teardown("the last session");
      continue;
    }
    if (g_dirty) {
      cold_gate();
      continue;
    }
    struct pollfd pf[3] = {{.fd = g_lis, .events = POLLIN}, {.fd = g_wake[0], .events = POLLIN}, {.fd = g_up_fd, .events = POLLIN}};
    int pn = poll(pf, 3, -1);
    if (pn < 0) continue;
    if (pf[1].revents) wake_clear();
    if (pf[2].revents && up_probe()) {
      say("the upstream stirred while no client was connected");
      teardown("an idle upstream fault");
      continue;
    }
    if (!pf[0].revents) continue;
    int cfd = accept(g_lis, NULL, NULL);
    if (cfd < 0) {
      if (errno != EINTR && errno != ECONNABORTED) { say("accept: %s; retrying", strerror(errno)); usleep(100000); }
      continue;
    }
    client_socket(cfd);
    tg_sockbuf(cfd);
    g_session++;
    if (g_cold_helper) g_dirty = 1;
    g_n_req = g_n_posted = g_n_cmdreg = g_n_map = g_n_mapfd = g_n_dropped = g_n_cut = g_n_refused = g_n_unknown = g_n_burst = 0;
    say("client %u connected", g_session);
    uint64_t t0 = tg_now_ns();
    int why = serve_client(cfd);
    close(cfd);
    say("client %u gone (%s) after %.1f ms: %lu requests (%lu posted), %lu PCI_COMMAND writes, %lu MAP_SYSMEM_FD, %lu MAP_SYSMEM, "
        "%lu reply bytes dropped, %lu cut messages dropped, %lu refused, %lu unknown commands answered, %lu replies taken in bursts",
        g_session, reason_name(why), ms_since(t0), g_n_req, g_n_posted, g_n_cmdreg, g_n_mapfd, g_n_map, g_n_dropped, g_n_cut,
        g_n_refused, g_n_unknown, g_n_burst);
    if (g_stats) {
      char what[40];
      snprintf(what, sizeof(what), "client %u, session", g_session);
      qos_class_t mq;
      st_qos(&mq);
      char extra[96];
      snprintf(extra, sizeof(extra), "; QoS: request side %s, reply side %s", qos_name(mq), qos_name(g_qos_reply));
      st_line(what, NULL, &g_h_sess, extra);
    }

    if (g_msg_cap > (1u << 20)) { free(g_msg); g_msg = NULL; g_msg_cap = 0; }
    if (g_rbuf_cap > (1u << 20)) { free(g_rbuf); g_rbuf = NULL; g_rbuf_cap = 0; }
    char who[32];
    snprintf(who, sizeof(who), "client %u", g_session);
    g_cold_due = g_cold_helper != NULL;
    teardown(who);
    if (g_cold_helper) cold_gate();
    g_cold_due = 0;
    if (g_term) finish_term();
  }
}
