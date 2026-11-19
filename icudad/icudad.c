// icudad, phase 1a: the card's owner. It is the TinyGPU server's only client and keeps that connection (the
// "upstream") while drivers come and go on its own socket, one at a time; further clients wait in its accept queue.
// It speaks the same protocol to both sides, so a driver only has to point its socket here. Its job beyond
// forwarding is the rule the design is built on (docs/design.zh-TW.md, decided 1-2): when a client goes, by end of
// file, error, crash or SIGKILL, icudad turns the card's bus mastering off through its own intact upstream, and reads
// it back, before anyone else gets the card. It never closes the upstream while bus mastering may be on: closing it
// runs TinyGPUDriverUserClient::Stop_Impl, which completes every DMA mapping without turning bus mastering off
// (TinyGPUDriverUserClient.cpp:78-97), and a card still mastering then DMAs into unmapped memory: the panic.
//
// THE UPSTREAM is common/tg_conn (the stream engine): every wait has a deadline, a reply is checked by tg_resp_check,
// a descriptor is attributed to the reply it came with, and the first fault latches the connection. icudad forwards
// on one thread, one request at a time: an answered request is a tg_call (its reply forwarded to the client before
// the next request is read), a posted write a tg_mmio_write. server.c answers strictly in order, so the client sees
// the same stream it would see from server.c; only the server-side overlap of a split read with the writes behind
// it is lost (those writes go one upstream round trip later).
//
// THE CLIENT SIDE is as in phase 0: a request goes upstream only once it has arrived whole and passed tg_req_check
// (common/tg.h: server.c's commands only, lengths and indexes in range, nothing that wraps), so a client that dies
// mid-message leaves nothing of it upstream; commands server.c does not handle are answered here, status 1, as
// server.c's `default` answers them. A reply that carries a descriptor goes to the client as one 17-byte sendmsg with
// the descriptor attached, as server.c sends it. Replies to the client have a deadline too (ICUDAD_CLIENT_MS): a
// client that stops reading is dropped, so it cannot hold the card, or SIGTERM, hostage. A zero-length MMIO_WRITE is
// not sent upstream (tg_mmio_write sends no chunk for it; server.c would write nothing for it either).
//
// THE STATE MACHINE
//   SERVING   one client. Its requests are forwarded, its replies returned. It ends on the client's end of file,
//             a receive error, a reply the client cannot take, a protocol violation icudad detects (a request
//             tg_req_check refuses; in --readonly, any non-read), an upstream fault (a reply out of contract, such
//             as a descriptor on a reply that carries none, is one: nothing of it is forwarded), or SIGTERM/SIGINT.
//   TEARDOWN  (a) the client is closed: nothing more of it is forwarded, and replies still owed to it are dropped.
//             (b) tg_conn_progress decides, not the state label: a request partly sent upstream is finished (its
//             payload is kept for that) and every owed reply is read and dropped, within ICUDAD_DRAIN_MS.
//             (c) the clear, on tg_rescue_call: CFG_READ PCI_COMMAND (offset 4, size 2), CFG_WRITE it with bit 2
//             cleared, UNCONDITIONALLY (whatever traffic was seen: the dext's TinyGPUDriver::Start_Impl turns bus
//             mastering on by itself, TinyGPUDriver.cpp:57-60), CFG_READ it back; bit 2 must read clear. Each call
//             within ICUDAD_CLEAR_MS. Every step is logged with its time.
//             (d) only then is the next client accepted. --readonly skips (c): it never writes (see below).
//   WEDGED    entered when (b) or (c) fails: an upstream timeout, a stream that cannot be drained (framing lost),
//             a failed verify. The upstream is NOT closed. New clients get server.c's refusal shape (status 1,
//             resp0 = length, then a message saying icudad is WEDGED; a tg_conn client reports it as CLOSED with the
//             message) and are closed. The log says WEDGED loudly. While the stream allows it, (b) and (c) are
//             retried with backoff (ICUDAD_RETRY_MS doubling to ICUDAD_RETRY_MAX_MS); the first retry that reads
//             bit 2 back clear returns to serving. A stream whose framing is lost (BROKEN) allows nothing: icudad
//             stays WEDGED, holding the connection, until an operator acts. SIGTERM/SIGINT do not make it exit
//             (exiting closes the upstream); it exits on its own once a retry verifies, if a signal asked it to.
//   GONE      the server ended the session itself (end of file, the peer reset or gone, or server.c's refusal of
//             the session before its first reply, server.c:192-196). Nothing icudad holds can be closed later, so it
//             says so and exits 1. Any other socket failure (the engine latches those CLOSED too) is WEDGED, for good.
// What an operator does when icudad is WEDGED: leave it running (it holds the session, which keeps the dext from
// tearing down the DMA mappings under a mastering card). Read its log for the cause. If the server answers again,
// icudad recovers by itself. If it does not (a server stuck in an IOKit call, or a BROKEN stream): with the card in
// view, decide whether to reboot (safest: nothing tears down DMA under a running card), or to SIGKILL icudad and then
// at once run the one-shot clear (macuda tools/tinynv_bmclear.c clear(): read, write without bit 2, read back) on the
// server's socket, accepting the window between the two.
//
// WHAT A PERSISTENT UPSTREAM SESSION ACCUMULATES, and the policy. The protocol has no unmap.
//   MAP_SYSMEM_FD  server.c map_sysmem_fd keeps each buffer (shm fd, mapping) in g_sysmem (server.c:152-154) and
//                  refuses past MAX_SYSMEM = 128 per session (:130). The dext's PrepareDMA appends a prepared
//                  IODMACommand to the user client's dmas array (TinyGPUDriverUserClient.cpp:138-160); there is no
//                  selector that releases one (:164). Both are released only when the session ends: server.c cleanup
//                  (:175-181, called at :256 when the client goes) munmaps and closes every buffer and IOServiceClose
//                  (:182) runs the user client's Stop_Impl, which completes and releases every DMA command (:78-97).
//                  On a persistent session the 129th MAP_SYSMEM_FD across all clients fails, and the wired, DART-mapped
//                  memory of every past client stays.
//   MAP_BAR        map_bar maps a BAR once and reuses it (server.c:123 `!g_bars[bar].addr`): at most 6, no growth.
//   POLICY: after a verified clear, a session on which any MAP_SYSMEM_FD was forwarded is recycled: icudad closes
//   it and connects again. Closing is safe then, by the reading above: Stop_Impl completes DMA with bus mastering
//   already off, the order the upstream fix asks for, and TinyGPUDriverUserClient::Start_Impl does not touch
//   PCI_COMMAND (:55-76; only TinyGPUDriver::Start_Impl, at device start, sets bus mastering), so the next session
//   starts with it off. Each client that maps DMA thus gets a fresh session, as under macuda (one server session per
//   run). A session with no DMA mapped is kept, so icudad stays the only client most of the time; while it
//   reconnects another client could take the server (the window the design's "always connected" rule avoids). If
//   the reconnect fails within ICUDAD_RECONNECT_MS, icudad holds nothing and exits 1. A byte cap was not chosen:
//   server.c's count limit, not bytes, is what ends a persistent session's DMA.
//   A latched connection that drained, cleared and read back with no DMA mapped is re-wrapped on the same socket
//   (tg_conn_init): the drain brought the stream back to a message boundary and the three rescue round trips show it
//   in step. A BROKEN or CLOSED one never is.
//
// --readonly: only CFG_READ, MAP_BAR and MMIO_READ are forwarded (tg_cmd_readonly, common/tg.h, which cites the
// server.c and dext lines showing that none of the three writes to the device). Any other command drops the client
// as soon as its header is whole: nothing of it is forwarded, and nothing after it. Only in this mode, and only with
// ICUDAD_REAL_READONLY_OK=1 as well, may the upstream be the real server's socket; the listen path never may. This
// mode never writes, the clear included: its teardown is the drain alone, and a WEDGED retry can only read PCI_COMMAND
// back (bit 2 clear recovers; set, it stays WEDGED). Its SIGTERM exits after the drain without a clear, as in phase 0:
// a read-only session maps no DMA (MAP_SYSMEM_FD is refused), so its Stop_Impl has nothing to complete.
//
// SIGNALS: SIGTERM and SIGINT only set a flag (the engine must never be called from a handler); the client is
// dropped at the next request boundary, the teardown runs, and icudad exits 0 after a verified clear. SIGPIPE is
// ignored, and every socket has SO_NOSIGPIPE. icudad's own crash or SIGKILL is not covered here: the hook for that is
// launchd (KeepAlive) plus the one-shot clear run when icudad exits abnormally (design.zh-TW.md, "它自己由 launchd
// 看管"); out of scope for this step.
#include "../common/tg_conn.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CBUF (256 << 10)   // client read buffer

// ---- configuration: every deadline, in milliseconds, from the environment ----
static uint64_t g_up_ms = 30000;        // ICUDAD_UP_TIMEOUT_MS: one forwarded call (RESET, a 64 MB transfer, a large
                                        // MAP_SYSMEM_FD all fit well inside it)
static uint64_t g_drain_ms = 30000;     // ICUDAD_DRAIN_MS: finishing a cut request and reading every owed reply
static uint64_t g_clear_ms = 5000;      // ICUDAD_CLEAR_MS: each of the clear's three calls
static uint64_t g_client_ms = 30000;    // ICUDAD_CLIENT_MS: a reply to the client
static uint64_t g_retry_ms = 1000;      // ICUDAD_RETRY_MS: WEDGED's first retry, doubling...
static uint64_t g_retry_max_ms = 60000; // ICUDAD_RETRY_MAX_MS: ...up to this
static uint64_t g_reconnect_ms = 10000; // ICUDAD_RECONNECT_MS: connecting again after a recycle

static tg_conn_t g_up;   // the upstream (static: the struct is large)
static int g_up_fd = -1, g_lis = -1, g_wake[2] = {-1, -1};
static const char *g_listen_path, *g_upath;
static int g_readonly, g_real_ok;
static volatile sig_atomic_t g_term;   // the signal that asked icudad to exit, 0 if none
static unsigned g_session;             // clients served
static unsigned g_upsess = 1;          // upstream sessions
static unsigned long g_sess_dma;       // MAP_SYSMEM_FD forwarded on this upstream session
static unsigned long g_sess_replies;   // replies read on this upstream session (re-wraps included): server.c's
                                       // refusal can only be the first (server.c:192-196)
static int g_wedged;
// per-client counters, printed when the client goes
static unsigned long g_n_req, g_n_posted, g_n_cmdreg, g_n_map, g_n_mapfd, g_n_dropped, g_n_cut, g_n_refused, g_n_unknown;
// the payload of a request cut mid-send upstream, kept until a drain finishes it (WEDGED retries need it again)
static uint8_t *g_cut;
static uint64_t g_cut_len;
static tg_req_t g_cut_req;
// buffers
static uint8_t *g_msg, *g_rbuf;   // a request's payload being received; a reply's tail
static size_t g_msg_cap, g_rbuf_cap;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "icudad: ");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}
static double ms_since(uint64_t t0) { return (double)(tg_now_ns() - t0) / 1e6; }
static const char *signame(int s) { return s == SIGINT ? "SIGINT" : "SIGTERM"; }

static void on_signal(int sig) {
  int e = errno;
  g_term = sig;
  if (g_wake[1] >= 0) (void)!write(g_wake[1], "x", 1);
  errno = e;
}
static void wake_clear(void) {
  char b[64];
  while (read(g_wake[0], b, sizeof(b)) > 0) {}
}

static void wedged(const char *why, int retry);
// The engine latches CLOSED on any socket failure. Only these causes show that the server ended the session (and so
// that closing the fd changes nothing): end of file, a peer reset or gone (tg_conn.c rx_some, tx_some, rx_stray), and
// server.c's refusal, which it sends only before a session's first reply (server.c:192-196). A refusal-shaped reply
// after a reply, or a failing poll, proves nothing: the session may be alive, with bus mastering on.
static int peer_gone(const char *cause) {
  if (strstr(cause, "refused the session")) return g_sess_replies == 0;
  return strstr(cause, "the peer ended the stream") || strstr(cause, strerror(EPIPE)) || strstr(cause, strerror(ECONNRESET)) ||
         strstr(cause, strerror(ENOTCONN));
}
// The upstream is latched CLOSED. When the server ended the session there is nothing left to hold open and nothing to
// clear through: exit 1. Otherwise the fd is kept: WEDGED, for good (a CLOSED stream allows no retry).
static void upstream_gone(const char *when) __attribute__((noreturn));
static void upstream_gone(const char *when) {
  char why[256];
  tg_conn_state(&g_up, why, sizeof(why));
  if (!peer_gone(why)) {
    char w[400];
    snprintf(w, sizeof(w), "the upstream socket failed %s (%s), but nothing shows that the server ended the session", when, why);
    wedged(w, 0);
    _exit(1);   // not reached: wedged() without a retry never returns
  }
  if (strstr(why, "refused the session"))
    say("upstream refused the session (server.c:192-196, no driver) %s: %s; upstream lost, exiting 1", when, why);
  else
    say("upstream lost %s (%s). The server ended the session itself, so bus mastering is as that session left it and "
        "icudad can no longer clear it. Operator: when the TinyGPU server is back, run the one-shot bus-master clear "
        "(macuda tools/tinynv_bmclear.c) before anything else. Exiting 1", when, why);
  if (g_listen_path) unlink(g_listen_path);
  _exit(1);
}

static int up_connect(void) {
  int fd = g_real_ok ? tg_connect_unguarded(g_upath) : tg_connect(g_upath);
  if (fd < 0) return -1;
  tg_conn_init(&g_up, fd);   // SO_NOSIGPIPE, FD_CLOEXEC, O_NONBLOCK: the fd is the engine's from here on
  g_up_fd = fd;
  g_sess_dma = 0;
  g_sess_replies = 0;
  return 0;
}

// ---- the client side ----

// wait for ev on fd, or a signal (the wake pipe): 1 ready, 0 the deadline passed, -1 a signal asked icudad to stop.
// stoppable 0: a signal does not end the wait (the WEDGED refusal, which a signal does not end either)
static int wait_client(int fd, short ev, uint64_t deadline, int stoppable) {
  for (;;) {
    if (g_term && stoppable) return -1;
    uint64_t now = tg_now_ns();
    if (now >= deadline) return 0;
    uint64_t ms = (deadline - now + 999999u) / 1000000u;
    struct pollfd p[2] = {{.fd = fd, .events = ev}, {.fd = g_wake[0], .events = POLLIN}};
    int n = poll(p, 2, ms > 600000 ? 600000 : (int)ms);
    if (n < 0 && errno != EINTR) return 0;
    if (n > 0 && p[0].revents) return 1;
    if (n > 0 && p[1].revents) wake_clear();
  }
}
// len bytes to the client, the first carrying `pass` (an fd, or -1), within the deadline. 0 sent, -1 not.
static int cl_send_x(int fd, const void *buf, size_t len, int pass, uint64_t deadline, int stoppable) {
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
    if (n > 0) { off += (size_t)n; pass = -1; continue; }   // the descriptor went with the first byte
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_client(fd, POLLOUT, deadline, stoppable) == 1) continue;
    return -1;
  }
  return 0;
}
static int cl_send(int fd, const void *buf, size_t len, int pass, uint64_t deadline) { return cl_send_x(fd, buf, len, pass, deadline, 1); }
static void client_socket(int cfd) {
  int one = 1, lowat = 2048;
  setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  setsockopt(cfd, SOL_SOCKET, SO_SNDLOWAT, &lowat, sizeof(lowat));   // a 17-byte reply goes whole or not at all
  int fl = fcntl(cfd, F_GETFD);
  if (fl != -1) fcntl(cfd, F_SETFD, fl | FD_CLOEXEC);
  fl = fcntl(cfd, F_GETFL);
  if (fl != -1) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
}

// While WEDGED: a client is answered as server.c answers when it has no driver (server.c:192-196): one receive of a
// request header, then status 1, resp0 = the message's length, resp1 0, the message; then closed.
static const char WEDGED_MSG[] =
    "icudad is WEDGED: the TinyGPU server did not answer in time, or its stream broke, while bus mastering may be on. "
    "icudad keeps the session open and retries the clear; it is not serving. See icudad's log.";
_Static_assert(sizeof(WEDGED_MSG) - 1 <= TG_MAX_ERRMSG, "a client's tg_resp_check takes messages up to TG_MAX_ERRMSG");
static void refuse_client(int cfd) {
  client_socket(cfd);
  if (wait_client(cfd, POLLIN, tg_deadline_ms(1000), 0) == 1) {
    uint8_t h[sizeof(tg_req_t)];
    (void)!recv(cfd, h, sizeof(h), 0);
  }
  tg_resp_t r = {.status = 1, .resp0 = sizeof(WEDGED_MSG) - 1, .resp1 = 0};
  uint64_t dl = tg_deadline_ms(1000);
  if (cl_send_x(cfd, &r, sizeof(r), -1, dl, 0) == 0) (void)cl_send_x(cfd, WEDGED_MSG, sizeof(WEDGED_MSG) - 1, -1, dl, 0);
  close(cfd);
  say("WEDGED: refused a client (server.c's refusal shape, with icudad's message)");
}

// ---- forwarding ----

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

// what phase 1 builds on: the bus-master bit and the DMA mappings, seen as they go by
static void note_request(const tg_req_t *q) {
  g_n_req++;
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
static void up_failed(const tg_req_t *q, int rc) {
  char why[256];
  int st = tg_conn_state(&g_up, why, sizeof(why));
  if (st == TG_CONN_PEER)
    say("upstream reply to command %u is out of contract (%s): a protocol violation; nothing of it forwarded, the client is dropped", q->cmd, why);
  else
    say("upstream call failed (command %u, rc %d): %s%s%s; the client is dropped", q->cmd, rc, tg_conn_state_name(st), *why ? ": " : "", why);
}
// a request was cut mid-send upstream: keep its payload, which the drain must send again
static void keep_cut(const tg_req_t *q, const uint8_t *payload, uint64_t pay) {
  tg_progress_t p;
  if (tg_conn_progress(&g_up, &p) || !p.send_partial || !p.send_payload_left) return;
  free(g_cut);
  g_cut_len = 0;
  g_cut = malloc(pay ? (size_t)pay : 1);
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

// One whole, validated request: upstream, and its reply (if any) back to the client. 0, or why the client ends.
static int forward(int cfd, const tg_req_t *q, const uint8_t *payload, uint64_t pay) {
  note_request(q);
  uint64_t dl = tg_deadline_ms(g_up_ms);
  if (q->cmd == CMD_MMIO_WRITE) {
    if (!pay) { say("MMIO_WRITE of 0 bytes at %#llx: nothing to send (server.c writes nothing for it)", (unsigned long long)q->arg0); return 0; }
    uint64_t sent = 0;
    int rc = tg_mmio_write(&g_up, q->bar, q->arg0, payload, pay, &sent, dl);
    if (rc == 0) return 0;
    keep_cut(q, payload, pay);
    up_failed(q, rc);
    return R_UPSTREAM;
  }
  if (q->cmd == CMD_MAP_SYSMEM_FD) g_sess_dma++;   // counted before the reply: a mapping may exist whatever comes back
  size_t cap = q->cmd == CMD_MMIO_READ && q->arg1 > TG_MAX_ERRMSG ? (size_t)q->arg1 : TG_MAX_ERRMSG;
  if (grow(&g_rbuf, &g_rbuf_cap, cap)) { say("out of memory for a %zu-byte reply; nothing sent upstream", cap); return R_INTERNAL; }
  tg_resp_t r;
  size_t tl = 0;
  int pass = -1;
  int rc = tg_call(&g_up, q, &r, g_rbuf, cap, &tl, q->cmd == CMD_MAP_SYSMEM_FD ? &pass : NULL, dl);
  if (rc != 0 && rc != 1) { up_failed(q, rc); return R_UPSTREAM; }
  if (q->cmd == CMD_MAP_SYSMEM_FD)
    say("MAP_SYSMEM_FD -> status %u, %llu bytes, index %llu", r.status, (unsigned long long)r.resp0, (unsigned long long)r.resp1);
  int refused = tg_conn_state(&g_up, NULL, 0) == TG_CONN_CLOSED;   // server.c refused the session with this reply
  if (!refused) g_sess_replies++;
  // the bytes server.c's framing implies; the engine read exactly those (tg_resp_check) into a buffer that holds them
  uint64_t want = r.status ? r.resp0 : q->cmd == CMD_MMIO_READ ? q->arg1 : 0;
  if (tl != want) {
    if (pass >= 0) close(pass);
    say("internal: a reply tail of %zu bytes where the framing says %llu; the client is dropped", tl, (unsigned long long)want);
    return R_INTERNAL;
  }
  uint64_t cdl = tg_deadline_ms(g_client_ms);
  int ok = cl_send(cfd, &r, sizeof(r), pass, cdl) == 0 && cl_send(cfd, g_rbuf, tl, -1, cdl) == 0;
  if (pass >= 0) close(pass);   // the client has its own copy now, or never will
  if (refused) return R_UPSTREAM;
  if (!ok) { g_n_dropped += sizeof(r) + tl; return R_CLIENT_GONE; }
  return 0;
}

// A command server.c does not handle gets what server.c would give it (status 1, resp0 0, server.c:249-252), from
// icudad. Everything before it was answered already. No payload is consumed: what follows is the next request.
static int answer_unknown(int cfd, const tg_req_t *q) {
  g_n_unknown++;
  say("command %u is not one server.c handles; answered status 1 here, nothing forwarded", q->cmd);
  tg_resp_t r = {.status = 1, .resp0 = 0, .resp1 = 0};
  return cl_send(cfd, &r, sizeof(r), -1, tg_deadline_ms(g_client_ms)) ? R_CLIENT_GONE : 0;
}

// An upstream that is readable while nothing is owed: end of file or bytes nobody asked for. tg_conn_drain with
// nothing owed looks (one MSG_PEEK, nothing consumed, nothing sent) and latches. 0 nothing there, 1 latched.
static int up_probe(void) { return tg_conn_drain(&g_up, NULL, 0, tg_deadline_ms(200)) != 0; }

// THE RULES, in this order: nothing goes upstream unless it is a whole, valid, allowlisted request; icudad never
// rewrites content; when in doubt the client is dropped. Every request passes tg_req_check, once, as soon as its
// 33-byte header is in hand and before any arithmetic on its fields; there is no path around it.
static int serve_client(int cfd) {
  static uint8_t buf[CBUF];
  uint8_t hdr[sizeof(tg_req_t)];
  size_t hlen = 0;      // header bytes in hand
  int checked = 0;      // the header is whole and passed tg_req_check
  tg_req_t q;
  uint64_t pay = 0;     // its payload length (<= TG_MAX_PAYLOAD)
  uint64_t plen = 0;    // payload bytes held in g_msg
  int rc = 0;
  for (;;) {
    if (g_term) { rc = R_TERM; break; }
    struct pollfd pf[3] = {{.fd = cfd, .events = POLLIN}, {.fd = g_wake[0], .events = POLLIN}, {.fd = g_up_fd, .events = POLLIN}};
    int pn = poll(pf, 3, -1);
    if (pn < 0) { if (errno == EINTR) continue; say("poll: %s", strerror(errno)); rc = R_INTERNAL; break; }
    if (pf[1].revents) { wake_clear(); continue; }
    if (pf[2].revents && up_probe()) { rc = R_UPSTREAM; break; }
    if (!pf[0].revents) continue;
    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (n <= 0) { rc = n == 0 ? R_EOF : R_CLIENT_ERR; break; }
    for (uint8_t *p = buf, *end = buf + n; p < end && !rc;) {
      if (g_term) { rc = R_TERM; break; }
      if (!checked) {
        size_t take = sizeof(hdr) - hlen < (size_t)(end - p) ? sizeof(hdr) - hlen : (size_t)(end - p);
        memcpy(hdr + hlen, p, take);
        hlen += take;
        p += take;
        if (hlen < sizeof(hdr)) break;
        memcpy(&q, hdr, sizeof(q));
        const char *why;
        int v = tg_req_check(&q, &pay, &why);
        if (g_readonly && !tg_cmd_readonly(q.cmd)) {   // before the TG_UNKNOWN answer: an unknown command drops too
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
        if (v == TG_UNKNOWN) { rc = answer_unknown(cfd, &q); continue; }
        checked = 1;
        plen = 0;
      }
      // the payload: pay - plen bytes still to come, both <= TG_MAX_PAYLOAD
      size_t avail = (size_t)(end - p);
      if (plen == 0 && avail >= pay) {   // whole in this read: straight from it
        checked = 0;
        rc = forward(cfd, &q, p, pay);
        p += pay;
        continue;
      }
      if (grow(&g_msg, &g_msg_cap, (size_t)pay)) { say("out of memory for a %llu-byte payload; dropping the client", (unsigned long long)pay); rc = R_INTERNAL; break; }
      size_t take = pay - plen < (uint64_t)avail ? (size_t)(pay - plen) : avail;
      memcpy(g_msg + plen, p, take);
      plen += take;
      p += take;
      if (plen == pay) { checked = 0; rc = forward(cfd, &q, g_msg, pay); }
    }
    if (rc) break;
  }
  if ((hlen || checked) && (rc == R_EOF || rc == R_CLIENT_ERR || rc == R_TERM)) {
    g_n_cut++;
    say("client cut a message after %llu of %llu bytes; dropped, nothing of it was forwarded",
        (unsigned long long)(checked ? sizeof(hdr) + plen : hlen), (unsigned long long)(checked ? sizeof(hdr) + pay : sizeof(hdr)));
  }
  return rc;
}

// ---- the teardown: drain, clear, verify ----

static int rescue(uint8_t cmd, uint64_t val, uint64_t *out, double *ms) {
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = 0, .arg0 = TG_PCI_COMMAND, .arg1 = 2, .arg2 = val};
  tg_resp_t r;
  uint64_t t0 = tg_now_ns();
  int rc = tg_rescue_call(&g_up, &q, &r, tg_deadline_ms(g_clear_ms));
  *ms = ms_since(t0);
  if ((rc == 0 || rc == 1) && tg_conn_state(&g_up, NULL, 0) != TG_CONN_CLOSED) g_sess_replies++;
  if (out) *out = r.resp0;
  return rc;
}
// why a rescue call failed; *retry says whether the stream may be tried again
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
// THE CLEAR. 0 when PCI_COMMAND was read back with bit 2 clear. verify_only: read it, write nothing (--readonly).
static int clear_bm(int verify_only, char *why, size_t n, int *retry) {
  uint64_t before = 0, after = 0;
  double m1, m2 = 0, m3;
  int rc = rescue(CMD_CFG_READ, 0, &before, &m1);
  if (rc) return rescue_failed("reading", rc, m1, why, n, retry);
  if (before == 0xffff) {   // config reads of all ones: no device answering; writing would set every other bit
    snprintf(why, n, "PCI_COMMAND reads 0xffff after %.1f ms: the card does not answer config reads; nothing written", m1);
    say("clear: %s", why);
    *retry = 1;
    return -1;
  }
  if (verify_only) {
    if (before & TG_PCI_COMMAND_MASTER) {
      snprintf(why, n, "readonly: PCI_COMMAND reads 0x%04llx, bit 2 set, and this mode never writes", (unsigned long long)before);
      say("clear: %s", why);
      *retry = 1;
      return -1;
    }
    say("clear: readonly: PCI_COMMAND read 0x%04llx (%.1f ms): bus master off, nothing written", (unsigned long long)before, m1);
    return 0;
  }
  uint64_t w = before & ~(uint64_t)TG_PCI_COMMAND_MASTER;   // unconditional: written whatever bit 2 reads
  rc = rescue(CMD_CFG_WRITE, w, NULL, &m2);
  if (rc) return rescue_failed("writing", rc, m2, why, n, retry);
  rc = rescue(CMD_CFG_READ, 0, &after, &m3);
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
// One attempt at (b) and (c). 0 done: drained, and cleared and read back (unless --readonly with an intact stream,
// whose teardown is the drain alone). -1: *why says what failed, *retry whether the stream allows another attempt.
static int settle(char *why, size_t n, int *retry) {
  tg_progress_t p;
  *retry = 1;
  if (tg_conn_progress(&g_up, &p)) { snprintf(why, n, "the connection is busy (cannot happen: one thread)"); return -1; }
  if (p.state == TG_CONN_CLOSED) upstream_gone("before the drain");
  // progress, not the state label: a LATE latch can sit beside a partly sent message (roadmap, step 2 notes)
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
    int rc = tg_conn_drain(&g_up, pl, pln, tg_deadline_ms(g_drain_ms));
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
    // nothing in flight: one look for anything nobody asked for, then the clear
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
  int latched = tg_conn_state(&g_up, NULL, 0) != TG_CONN_OK;
  if (g_readonly && !g_wedged && !latched) { say("clear: readonly: none (it would be a write)"); return 0; }
  return clear_bm(g_readonly, why, n, retry);
}

static void finish_term(void) __attribute__((noreturn));
static void finish_term(void) {
  say("%s: %s; closing the upstream and exiting 0", signame(g_term),
      g_readonly ? "readonly: nothing was written, no DMA was mapped" : "bus master off and read back");
  if (g_listen_path) unlink(g_listen_path);
  close(g_up_fd);
  exit(0);
}

// After a verified clear: recycle a session that holds DMA mappings, re-wrap a latched one, or keep it as it is.
static void after_clear(void) {
  if (g_term) finish_term();
  char why[256];
  int st = tg_conn_state(&g_up, why, sizeof(why));
  if (g_sess_dma) {
    say("recycling the upstream session %u after a verified clear: %lu MAP_SYSMEM_FD forwarded on it, which server.c and "
        "the dext release only when it ends (server.c:175-182, TinyGPUDriverUserClient.cpp:78-97); closing it and connecting again",
        g_upsess, g_sess_dma);
    close(g_up_fd);
    g_up_fd = -1;
    uint64_t t0 = tg_now_ns(), deadline = tg_deadline_ms(g_reconnect_ms), delay = 10;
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
    say("upstream session %u connected in %.1f ms", g_upsess, ms_since(t0));
  } else if (st != TG_CONN_OK) {
    say("upstream was latched %s (%s); drained, cleared and read back in step, no DMA mapped: re-wrapping the same connection",
        tg_conn_state_name(st), why);
    tg_conn_init(&g_up, g_up_fd);
  }
}

// Wait ms, refusing every client that connects, and noting signals (which do not end the wait: see WEDGED).
static void wedged_wait(uint64_t ms) {
  uint64_t deadline = tg_deadline_ms(ms);
  static int told;
  for (;;) {
    if (g_term && !told) {
      told = 1;
      say("WEDGED: %s received, not exiting: exiting would close the upstream with bus mastering possibly on (the dext bug). "
          "icudad exits by itself once a retry reads bit 2 back clear; SIGKILL leaves the card to the one-shot clear", signame(g_term));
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
// WEDGED: returns only after a retry verified the clear (and after_clear ran), or never.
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
    say("WEDGED: attempt %u in %llu ms", attempt, (unsigned long long)delay);
    wedged_wait(delay);
    char w[512];
    if (settle(w, sizeof(w), &retry) == 0) {
      say("WEDGED -> recovered on attempt %u after %.1f s: bus mastering read back off", attempt, ms_since(t0) / 1000.0);
      g_wedged = 0;
      after_clear();
      return;
    }
    say("WEDGED: attempt %u failed: %s", attempt, w);
    delay = delay * 2 > g_retry_max_ms ? g_retry_max_ms : delay * 2;
  }
}

// (b) to (d) for whoever just left (a client, or nobody: a signal or an upstream fault while idle)
static void teardown(const char *who) {
  uint64_t t0 = tg_now_ns();
  char why[512];
  int retry;
  if (settle(why, sizeof(why), &retry)) wedged(why, retry);   // returns once recovered (after_clear done), or never
  else after_clear();
  say("teardown of %s done in %.1f ms; accepting the next client", who, ms_since(t0));
}

// ---- main ----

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
  fprintf(stderr, "usage: icudad [--readonly] --listen PATH --upstream PATH   (or ICUDAD_LISTEN / ICUDAD_UPSTREAM)\n"
                  "  deadlines (ms, from the environment): ICUDAD_UP_TIMEOUT_MS ICUDAD_DRAIN_MS ICUDAD_CLEAR_MS ICUDAD_CLIENT_MS\n"
                  "  ICUDAD_RETRY_MS ICUDAD_RETRY_MAX_MS ICUDAD_RECONNECT_MS\n");
  exit(2);
}

int main(int argc, char **argv) {
  const char *lpath = getenv("ICUDAD_LISTEN"), *upath = getenv("ICUDAD_UPSTREAM");
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--listen") && i + 1 < argc) lpath = argv[++i];
    else if (!strcmp(argv[i], "--upstream") && i + 1 < argc) upath = argv[++i];
    else if (!strcmp(argv[i], "--readonly")) g_readonly = 1;
    else usage();
  }
  if (!lpath || !*lpath || !upath || !*upath) usage();
  g_up_ms = env_ms("ICUDAD_UP_TIMEOUT_MS", g_up_ms);
  g_drain_ms = env_ms("ICUDAD_DRAIN_MS", g_drain_ms);
  g_clear_ms = env_ms("ICUDAD_CLEAR_MS", g_clear_ms);
  g_client_ms = env_ms("ICUDAD_CLIENT_MS", g_client_ms);
  g_retry_ms = env_ms("ICUDAD_RETRY_MS", g_retry_ms);
  g_retry_max_ms = env_ms("ICUDAD_RETRY_MAX_MS", g_retry_max_ms);
  g_reconnect_ms = env_ms("ICUDAD_RECONNECT_MS", g_reconnect_ms);
  if (g_retry_max_ms < g_retry_ms) g_retry_max_ms = g_retry_ms;
  // checked here, before anything touches either path; tg_connect and tg_listen check again. The upstream alone may
  // be the real socket, and only with --readonly AND ICUDAD_REAL_READONLY_OK=1; the listen path never may.
  int up_real = tg_is_real_socket(upath);
  g_real_ok = up_real && tg_real_readonly_ok(g_readonly);
  if ((up_real && !g_real_ok) || tg_is_real_socket(lpath)) {
    say("refusing: %s is the real TinyGPU server's socket; iCuda never touches it%s",
        tg_is_real_socket(lpath) ? lpath : upath,
        tg_is_real_socket(lpath) ? "" : " (only --readonly with " TG_REAL_READONLY_ENV "=1 may use it as upstream)");
    return 2;
  }
  g_upath = upath;
  signal(SIGPIPE, SIG_IGN);   // never die of it; every socket also has SO_NOSIGPIPE
  if (pipe(g_wake)) { say("pipe: %s", strerror(errno)); return 1; }
  for (int k = 0; k < 2; k++) {
    fcntl(g_wake[k], F_SETFL, fcntl(g_wake[k], F_GETFL) | O_NONBLOCK);
    fcntl(g_wake[k], F_SETFD, FD_CLOEXEC);
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;   // no SA_RESTART: a wait wakes and looks at the flag; the engine retries EINTR itself
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);
  if (g_real_ok) say("readonly: upstream %s is the real server's socket; allowed by --readonly and " TG_REAL_READONLY_ENV "=1", upath);
  if (up_connect()) return 1;
  // nothing has been sent on the upstream yet if listening fails: a session that carried no request has nothing to clear
  if ((g_lis = tg_listen(lpath, 16)) < 0) return 1;
  fcntl(g_lis, F_SETFD, FD_CLOEXEC);
  g_listen_path = lpath;
  say("listening on %s, upstream %s%s; deadlines: call %llu ms, drain %llu ms, clear %llu ms, client %llu ms", lpath, upath,
      g_readonly ? " (readonly: CFG_READ, MAP_BAR, MMIO_READ only)" : "", (unsigned long long)g_up_ms, (unsigned long long)g_drain_ms,
      (unsigned long long)g_clear_ms, (unsigned long long)g_client_ms);

  for (;;) {
    if (g_term) {
      if (g_readonly) finish_term();   // readonly: nothing to clear (see the header)
      say("%s with no client connected: clearing bus mastering before exiting", signame(g_term));
      teardown("the last session");   // exits after a verified clear; WEDGED otherwise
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
    g_n_req = g_n_posted = g_n_cmdreg = g_n_map = g_n_mapfd = g_n_dropped = g_n_cut = g_n_refused = g_n_unknown = 0;
    say("client %u connected", g_session);
    uint64_t t0 = tg_now_ns();
    int why = serve_client(cfd);
    close(cfd);   // (a): nothing more of it is forwarded, and nothing more is sent to it
    say("client %u gone (%s) after %.1f ms: %lu requests (%lu posted), %lu PCI_COMMAND writes, %lu MAP_SYSMEM_FD, %lu MAP_SYSMEM, "
        "%lu reply bytes dropped, %lu cut messages dropped, %lu refused, %lu unknown commands answered",
        g_session, reason_name(why), ms_since(t0), g_n_req, g_n_posted, g_n_cmdreg, g_n_mapfd, g_n_map, g_n_dropped, g_n_cut,
        g_n_refused, g_n_unknown);
    // a buffer grown for a bulk transfer is not kept for the next client
    if (g_msg_cap > (1u << 20)) { free(g_msg); g_msg = NULL; g_msg_cap = 0; }
    if (g_rbuf_cap > (1u << 20)) { free(g_rbuf); g_rbuf = NULL; g_rbuf_cap = 0; }
    char who[32];
    snprintf(who, sizeof(who), "client %u", g_session);
    teardown(who);
  }
}
