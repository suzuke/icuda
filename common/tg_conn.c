// The stream engine: see tg_conn.h for the contract. Everything here is non-blocking I/O (O_NONBLOCK, set at init,
// and MSG_DONTWAIT) waited on with poll() against an absolute deadline, so no syscall can outlast one.
#include "tg_conn.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
_Static_assert(TG_PIPE_SLOTS == 64, "a token's low 6 bits are its slot");
_Static_assert(TG_MAX_PAYLOAD % 4 == 0, "chunks keep server.c's 32-bit mmio_copy word-wise across them");
_Static_assert(TG_OWED_MAX > TG_PIPE_SLOTS, "every split read in flight, plus a call, fits in the owed queue");

enum { K_CALL = 1, K_READ };   // what an owed reply is for: the call waiting on it, or a split read's slot
enum { S_FREE = 0, S_ISSUED, S_DONE, S_LOST };   // a split read's slot
enum { FR_OK = 0, FR_BAD = 1 };  // rx_frame: a reply read whole, in contract or not (TG_E_DEAD: not read whole)

uint64_t tg_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t tg_deadline_ms(uint64_t ms) {
  uint64_t now = tg_now_ns();
  return ms > (UINT64_MAX - now) / 1000000ull ? UINT64_MAX : now + ms * 1000000ull;
}

const char *tg_conn_state_name(int s) {
  switch (s) {
  case TG_CONN_OK: return "OK";
  case TG_CONN_LATE: return "LATE";
  case TG_CONN_DESYNC: return "DESYNC";
  case TG_CONN_PEER: return "PEER";
  case TG_CONN_BROKEN: return "BROKEN";
  case TG_CONN_CLOSED: return "CLOSED";
  default: return "?";
  }
}

// ---- the latch: the first cause wins, and stays ----
static void latch(tg_conn_t *c, int st, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void latch(tg_conn_t *c, int st, const char *fmt, ...) {
  if (st == TG_CONN_BROKEN || st == TG_CONN_CLOSED) atomic_store(&c->drainable, 0);
  int exp = 0;
  if (!atomic_compare_exchange_strong(&c->claimed, &exp, 1)) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(c->why, sizeof(c->why), fmt, ap);
  va_end(ap);
  atomic_store_explicit(&c->state, st, memory_order_release);
}
static int latched(tg_conn_t *c) { return atomic_load_explicit(&c->state, memory_order_acquire) != TG_CONN_OK; }

// ---- exclusion: one entrant per half; a second one touches nothing ----
static int grab(_Atomic int *f) { int e = 0; return atomic_compare_exchange_strong(f, &e, 1); }
static void drop(_Atomic int *f) { atomic_store(f, 0); }
static int grab_both(tg_conn_t *c) {
  if (!grab(&c->send_busy)) return 0;
  if (!grab(&c->recv_busy)) { drop(&c->send_busy); return 0; }
  c->tx_holds_rx = 1;
  return 1;
}
static void drop_both(tg_conn_t *c) { c->tx_holds_rx = 0; drop(&c->recv_busy); drop(&c->send_busy); }
// The O_NONBLOCK tripwire (tg_conn.h, "THE FD IS THE ENGINE'S"): nonzero when something cleared it on the fd or a
// copy. A failing fcntl (a closed fd) is let through: the I/O then fails and latches CLOSED, as it should.
static int nb_lost(const tg_conn_t *c) {
  int fl = fcntl(c->fd, F_GETFL);
  return fl != -1 && !(fl & O_NONBLOCK);
}
static int rx_frame(tg_conn_t *c, uint64_t deadline);

void tg_conn_init(tg_conn_t *c, int fd) {
  memset(c, 0, sizeof(*c));
  c->fd = fd;
  atomic_init(&c->state, TG_CONN_OK);
  atomic_init(&c->claimed, 0);
  atomic_init(&c->drainable, 1);
  atomic_init(&c->send_busy, 0);
  atomic_init(&c->recv_busy, 0);
  atomic_init(&c->owed, 0);
  atomic_init(&c->n_eintr, 0);
  atomic_init(&c->head, 0);
  atomic_init(&c->tail, 0);
  atomic_init(&c->tx_partial, 0);
  atomic_init(&c->first_cmd, -1);
  for (int i = 0; i < TG_OWED_MAX; i++) atomic_init(&c->ring[i].dead, 0);
  for (int i = 0; i < TG_PIPE_SLOTS; i++) atomic_init(&c->slots[i].st, S_FREE);
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  int fl = fcntl(fd, F_GETFD);
  if (fl != -1) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
  // non-blocking for real: macOS ignores MSG_DONTWAIT on a unix socket's send, which blocks on a full socket (measured
  // on Darwin 24.5). The low-water mark is pinned so a 33-byte header send stays all or nothing: with less free space
  // than the header, space < lowat, and the kernel answers EAGAIN instead of sending part of it.
  fl = fcntl(fd, F_GETFL);
  if (fl != -1 && !(fl & O_NONBLOCK)) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int lowat = 2048;
  setsockopt(fd, SOL_SOCKET, SO_SNDLOWAT, &lowat, sizeof(lowat));
}
int tg_conn_fd(const tg_conn_t *c) { return c->fd; }
void tg_conn_set_stop(tg_conn_t *c, const _Atomic int *flag) { c->stop = flag; }
static int stopped(const tg_conn_t *c) { return c->stop && atomic_load_explicit(c->stop, memory_order_relaxed); }
void tg_conn_set_cut(tg_conn_t *c, int fd) { c->cut_on = fd >= 0; c->cut_fd = fd; }

int tg_conn_state(tg_conn_t *c, char *why, size_t n) {
  int s = atomic_load_explicit(&c->state, memory_order_acquire);
  if (why && n) snprintf(why, n, "%s", s == TG_CONN_OK ? "" : c->why);
  return s;
}

// ---- waiting ----
// 1 ready (or an error the next call will report), 0 the deadline passed (or the caller's cut descriptor is readable:
// tg_conn_set_cut), -1 poll itself failed
static int wait_io(tg_conn_t *c, short ev, uint64_t deadline) {
  for (;;) {
    uint64_t now = tg_now_ns();
    if (now >= deadline) return 0;
    uint64_t ms = (deadline - now + 999999u) / 1000000u;
    struct pollfd p[2] = {{.fd = c->fd, .events = ev, .revents = 0}, {.fd = c->cut_fd, .events = POLLIN, .revents = 0}};
    int n = poll(p, c->cut_on ? 2 : 1, ms > INT_MAX ? INT_MAX : (int)ms);
    if (n > 0 && c->cut_on && p[1].revents) return 0;   // cut: as at the deadline
    if (n > 0) return 1;
    if (n == 0) continue;   // the clock decides, not poll's rounding
    if (errno == EINTR) { atomic_fetch_add(&c->n_eintr, 1); continue; }
    return -1;
  }
}

// ---- the send half ----
// A send found the peer gone. server.c's refusal (server.c:192-196) may be waiting in the receive buffer: it sends
// the message, then ends the session, so a write still going out meets a closed socket. When no reply has been read
// yet and the receive half is this thread's (held, or free to take), read it there, so the cause kept is the refusal
// and its message rather than the failed send. A receiver busy on another thread reads it itself, if it gets there
// first; otherwise the cause is the failed send.
static void refusal_probe(tg_conn_t *c) {
  int mine = c->tx_holds_rx;
  if (!mine && !grab(&c->recv_busy)) return;
  if (!c->rx_any && !c->rx_have && atomic_load(&c->first_cmd) >= 0) {
    tg_resp_t r;
    ssize_t k;
    do k = recv(c->fd, &r, sizeof(r), MSG_PEEK | MSG_DONTWAIT); while (k < 0 && errno == EINTR);
    if (k == (ssize_t)sizeof(r) && tg_resp_refusal(&r)) (void)rx_frame(c, tg_now_ns() + 200000000ull);   // all there: the peer is gone
  }
  if (!mine) drop(&c->recv_busy);
}
// Up to n bytes from p. >0 sent, 0 the deadline passed with nothing more sent, -1 the socket failed (latched CLOSED).
static ssize_t tx_some(tg_conn_t *c, const void *p, size_t n, uint64_t deadline) {
  for (;;) {
    // the owner's stop flag (tg_conn_set_stop), before every send: no new header, no further piece of a payload
    if (stopped(c)) { latch(c, TG_CONN_BROKEN, "the owner's stop flag is set: nothing more is sent"); return -1; }
    ssize_t k = send(c->fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (k > 0) return k;
    if (k < 0 && errno == EINTR) { atomic_fetch_add(&c->n_eintr, 1); continue; }
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      int w = wait_io(c, POLLOUT, deadline);
      if (w > 0) continue;
      if (w == 0) return 0;
      latch(c, TG_CONN_CLOSED, "poll before a send failed: %s", strerror(errno));
      return -1;
    }
    int err = k == 0 ? 0 : errno;
    if (err == EPIPE || err == ECONNRESET || err == ENOTCONN) refusal_probe(c);
    latch(c, TG_CONN_CLOSED, "send failed: %s", err ? strerror(err) : "nothing sent");
    return -1;
  }
}
// The rest of the message in tx_*: the header from the engine's own copy, in sends of its own (one, unless the socket
// is nearly full), then the payload from `payload`. 0 out whole, 1 the deadline passed, -1 the socket failed.
static int tx_run(tg_conn_t *c, const uint8_t *payload, uint64_t deadline) {
  while (c->tx_hdr_sent < sizeof(tg_req_t)) {
    ssize_t k = tx_some(c, (const uint8_t *)&c->tx_q + c->tx_hdr_sent, sizeof(tg_req_t) - (size_t)c->tx_hdr_sent, deadline);
    if (k <= 0) return k == 0 ? 1 : -1;
    c->tx_hdr_sent += (uint64_t)k;
  }
  while (c->tx_pay_sent < c->tx_pay_len) {
    uint64_t left = c->tx_pay_len - c->tx_pay_sent;
    ssize_t k = tx_some(c, payload + c->tx_pay_sent, left > (1u << 30) ? (size_t)1 << 30 : (size_t)left, deadline);
    if (k <= 0) return k == 0 ? 1 : -1;
    c->tx_pay_sent += (uint64_t)k;
  }
  atomic_store(&c->tx_partial, 0);
  return 0;
}
// One whole message (q passed tg_req_check; payload is its plen bytes). An answered one is queued as owed first, as
// `kind` with sequence `seq`, so a receiver on another thread can match its reply. 0 sent whole, TG_E_FULL nothing
// sent, TG_E_DEAD latched.
static int send_msg(tg_conn_t *c, const tg_req_t *q, const void *payload, uint64_t plen, int kind, uint64_t seq, uint64_t deadline) {
  struct tg_owed *e = NULL;
  // the session's first message: only its reply can be server.c's refusal (tg_resp_check's `first`)
  int set_first = atomic_load(&c->first_cmd) < 0;
  if (tg_req_answered(q->cmd)) {
    uint64_t t = atomic_load_explicit(&c->tail, memory_order_relaxed);
    if (t - atomic_load_explicit(&c->head, memory_order_acquire) >= TG_OWED_MAX) return TG_E_FULL;
    e = &c->ring[t % TG_OWED_MAX];
    e->q = *q;
    e->seq = seq;
    e->kind = (uint8_t)kind;
    e->first = (uint8_t)set_first;
    atomic_store_explicit(&e->dead, 0, memory_order_relaxed);
    atomic_fetch_add(&c->owed, 1);
    atomic_store_explicit(&c->tail, t + 1, memory_order_release);
  }
  if (set_first) atomic_store(&c->first_cmd, q->cmd);
  c->tx_q = *q;
  c->tx_hdr_sent = 0;
  c->tx_pay_len = plen;
  c->tx_pay_sent = 0;
  atomic_store(&c->tx_partial, 1);
  int rc = tx_run(c, payload, deadline);
  if (rc == 0) return 0;
  if (c->tx_hdr_sent == 0) {
    // nothing of it went out: the stream is on a boundary, and no reply will come for it
    atomic_store(&c->tx_partial, 0);
    if (set_first) atomic_store(&c->first_cmd, -1);   // the session's first message is still to come
    if (e) { atomic_store_explicit(&e->dead, 1, memory_order_release); atomic_fetch_sub(&c->owed, 1); }
    if (rc > 0) latch(c, TG_CONN_LATE, "a send waited past its deadline with nothing of it sent (cmd %u)", q->cmd);
  } else if (rc > 0) {
    latch(c, TG_CONN_DESYNC, "a send stopped at its deadline mid-message: %llu of %llu bytes of a cmd %u request sent",
          (unsigned long long)(c->tx_hdr_sent + c->tx_pay_sent), (unsigned long long)(sizeof(tg_req_t) + plen), q->cmd);
  }
  return TG_E_DEAD;
}

// ---- the receive half ----
static void close_rx_fds(tg_conn_t *c) {
  for (int i = 0; i < c->rx_nfds; i++) close(c->rx_fds[i]);
  c->rx_nfds = 0;
}
static void take_fds(tg_conn_t *c, struct msghdr *m) {
  if (m->msg_flags & MSG_CTRUNC) c->rx_ctrunc = 1;
  for (struct cmsghdr *h = CMSG_FIRSTHDR(m); h; h = CMSG_NXTHDR(m, h)) {
    if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS || h->cmsg_len < CMSG_LEN(0)) continue;
    size_t n = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    for (size_t i = 0; i < n; i++) {
      int fd;
      memcpy(&fd, CMSG_DATA(h) + i * sizeof(int), sizeof(int));
      int fl = fcntl(fd, F_GETFD);   // close-on-exec at once (no MSG_CMSG_CLOEXEC on macOS)
      if (fl != -1) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
      if (c->rx_nfds < TG_RX_FDS) c->rx_fds[c->rx_nfds++] = fd;
      else { close(fd); c->rx_ctrunc = 1; }
    }
  }
}
// Up to n bytes into p, never past the current reply, with any descriptors that come along. >0 bytes, 0 the deadline
// passed, -1 the socket failed or ended (latched CLOSED).
static ssize_t rx_some(tg_conn_t *c, void *p, size_t n, uint64_t deadline) {
  for (;;) {
    union { char b[CMSG_SPACE(TG_RX_FDS * sizeof(int))]; struct cmsghdr align; } cb;
    struct iovec iov = {.iov_base = p, .iov_len = n};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof(cb.b)};
    ssize_t k = recvmsg(c->fd, &m, MSG_DONTWAIT);
    if (k >= 0 && m.msg_controllen > 0) take_fds(c, &m);
    if (k > 0) return k;
    if (k == 0) {
      latch(c, TG_CONN_CLOSED, "the peer ended the stream%s", c->rx_have ? " in the middle of a reply" : "");
      return -1;
    }
    if (errno == EINTR) { atomic_fetch_add(&c->n_eintr, 1); continue; }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      int w = wait_io(c, POLLIN, deadline);
      if (w > 0) continue;
      if (w == 0) return 0;
      latch(c, TG_CONN_CLOSED, "poll before a receive failed: %s", strerror(errno));
      return -1;
    }
    latch(c, TG_CONN_CLOSED, "recvmsg failed: %s", strerror(errno));
    return -1;
  }
}
static uint64_t rx_progress(const tg_conn_t *c) { return c->rx_have + (c->rx_whole ? c->rx_tail - c->rx_left : 0); }
static int rx_late(tg_conn_t *c) {
  if (rx_progress(c) == 0 && !atomic_load(&c->tx_partial))
    latch(c, TG_CONN_LATE, "a reply did not come by its deadline (%u owed)", (unsigned)atomic_load(&c->owed));
  else
    latch(c, TG_CONN_DESYNC, "a reply stopped at its deadline mid-message: %llu bytes of it in hand", (unsigned long long)rx_progress(c));
  return TG_E_DEAD;
}
// The owed request the reply now in hand answers: the oldest one still live. Requests that never went out are
// marked dead before anything is sent after them, so their entries are passed over here.
static struct tg_owed *rx_match(tg_conn_t *c) {
  uint64_t t = atomic_load_explicit(&c->tail, memory_order_acquire);
  uint64_t h = atomic_load_explicit(&c->head, memory_order_relaxed);
  while (h < t && atomic_load_explicit(&c->ring[h % TG_OWED_MAX].dead, memory_order_acquire)) {
    h++;
    atomic_store_explicit(&c->head, h, memory_order_release);
  }
  if (h >= t) return NULL;
  c->rx_idx = h;
  return &c->ring[h % TG_OWED_MAX];
}
// where the next tail bytes of entry e go: the waiting call's buffer, a split read's slot, or nowhere (dst NULL)
static void rx_target(tg_conn_t *c, const struct tg_owed *e, const tg_resp_t *r, uint8_t **dst, size_t *room) {
  uint64_t off = c->rx_tail - c->rx_left;
  *dst = NULL;
  *room = 0;
  if (off != c->rx_stored) return;   // a gap (the call gave up mid-tail): the rest goes nowhere
  if (c->rx_refused) {   // the refusal's message, whole, for the cause (and the call's tail, at the hand-over)
    if (off < sizeof(c->rx_msg)) { *dst = c->rx_msg + off; *room = sizeof(c->rx_msg) - (size_t)off; }
    return;
  }
  if (!e) return;
  if (e->kind == K_CALL && c->call_on && e->seq == c->call_seq && c->call_tail && off < c->call_cap) {
    *dst = (uint8_t *)c->call_tail + off;
    *room = c->call_cap - (size_t)off;
  } else if (e->kind == K_READ && r->status == 0) {
    struct tg_slot *s = &c->slots[e->seq & (TG_PIPE_SLOTS - 1)];
    if (s->seq == e->seq && off < sizeof(s->val)) { *dst = s->val + off; *room = sizeof(s->val) - (size_t)off; }
  }
}
// The cause for server.c's refusal: its message, printable bytes only (it is the peer's), as far as `why` holds.
static void latch_refused(tg_conn_t *c, uint64_t n) {
  char m[200];
  size_t k = n < sizeof(m) - 1 ? (size_t)n : sizeof(m) - 1;
  for (size_t i = 0; i < k; i++) m[i] = c->rx_msg[i] >= 0x20 && c->rx_msg[i] < 0x7f ? (char)c->rx_msg[i] : '?';
  m[k] = 0;
  latch(c, TG_CONN_CLOSED, "the server refused the session (server.c:192-196): %s", m);
}
// Read the reply at the head of the owed queue to its end (resuming one cut before) and hand it to what waits for it:
// the call, a token's slot, or nobody (then any descriptor is closed). FR_OK in contract; FR_BAD read whole but out of
// contract (latched PEER; the stream is on a boundary); TG_E_DEAD not read whole (deadline, framing, socket).
// server.c's refusal, the session's first reply (server.c:192-196), is read whole and latches CLOSED: FR_OK when it
// answers an owed request (handed over as a status-1 reply), TG_E_DEAD when it answers a posted first write.
static int rx_frame(tg_conn_t *c, uint64_t deadline) {
  uint8_t sink[16384];   // dropped bytes only
  while (c->rx_have < sizeof(tg_resp_t)) {
    ssize_t k = rx_some(c, c->rx_hdr + c->rx_have, sizeof(tg_resp_t) - (size_t)c->rx_have, deadline);
    if (k == 0) return rx_late(c);
    if (k < 0) { close_rx_fds(c); return TG_E_DEAD; }
    c->rx_have += (uint64_t)k;
  }
  tg_resp_t r;
  memcpy(&r, c->rx_hdr, sizeof(r));
  if (!c->rx_whole) {
    int first = !c->rx_any;   // the session's first reply: only it can be the refusal
    c->rx_any = 1;
    struct tg_owed *e = NULL;
    tg_req_t q;
    if (first && tg_resp_refusal(&r) && atomic_load(&c->first_cmd) == CMD_MMIO_WRITE) {
      // The session began with a posted write. server.c answers a write only with its refusal, so this reply is
      // that write's, not the oldest owed request's (one sent after it, whose reply will never come).
      memset(&q, 0, sizeof(q));
      q.cmd = CMD_MMIO_WRITE;
      c->rx_noentry = 1;
    } else {
      e = rx_match(c);
      if (!e) {
        close_rx_fds(c);
        latch(c, TG_CONN_BROKEN, "a reply came that no request asked for (status %u resp0 %#llx)", r.status, (unsigned long long)r.resp0);
        return TG_E_DEAD;
      }
      q = e->q;
      first = first && e->first;
      c->rx_noentry = 0;
    }
    uint64_t tail;
    int want;
    const char *why;
    int v = tg_resp_check(&q, &r, first, &tail, &want, &why);
    if (v == TG_RESP_BROKEN) {
      close_rx_fds(c);
      latch(c, TG_CONN_BROKEN, "the reply to a cmd %u request is out of step: %s (status %u resp0 %#llx)", q.cmd, why, r.status,
            (unsigned long long)r.resp0);
      return TG_E_DEAD;
    }
    c->rx_whole = 1;
    c->rx_verdict = v;
    c->rx_refused = v == TG_RESP_REFUSED;
    c->rx_cmd = q.cmd;
    c->rx_why = why;
    c->rx_want_fd = want;
    c->rx_tail = c->rx_left = tail;
    c->rx_stored = 0;
  }
  struct tg_owed *e = c->rx_noentry ? NULL : &c->ring[c->rx_idx % TG_OWED_MAX];
  while (c->rx_left) {
    uint8_t *dst;
    size_t room;
    rx_target(c, e, &r, &dst, &room);
    if (!dst) { dst = sink; room = sizeof(sink); }
    size_t n = c->rx_left < (uint64_t)room ? (size_t)c->rx_left : room;
    ssize_t k = rx_some(c, dst, n, deadline);
    if (k == 0) return rx_late(c);
    if (k < 0) { close_rx_fds(c); return TG_E_DEAD; }
    if (dst != sink) c->rx_stored += (uint64_t)k;
    c->rx_left -= (uint64_t)k;
  }
  // read whole: the descriptors, the verdict, then the hand-over
  int v = c->rx_verdict, fd = -1;
  const char *why = c->rx_why;
  int want = c->rx_want_fd ? 1 : 0;
  if (c->rx_ctrunc) { v = TG_RESP_BAD; why = "descriptors cut (MSG_CTRUNC): more than a reply may carry"; }
  else if (c->rx_nfds != want) {
    v = TG_RESP_BAD;
    why = !want ? "a descriptor on a reply that carries none" : c->rx_nfds ? "more than one descriptor on a MAP_SYSMEM_FD reply"
                                                                           : "no descriptor on a MAP_SYSMEM_FD reply";
  }
  if (v == TG_RESP_OK && c->rx_nfds == 1) { fd = c->rx_fds[0]; c->rx_nfds = 0; }
  close_rx_fds(c);
  int refused = v == TG_RESP_REFUSED;
  uint64_t stored = c->rx_stored;
  c->rx_have = 0;
  c->rx_whole = 0;
  c->rx_ctrunc = 0;
  c->rx_refused = 0;
  c->rx_noentry = 0;
  if (e) {
    atomic_store_explicit(&c->head, c->rx_idx + 1, memory_order_release);
    atomic_fetch_sub(&c->owed, 1);
  }
  if (e && e->kind == K_CALL && c->call_on && e->seq == c->call_seq) {
    c->call_done = 1;
    c->call_ok = v == TG_RESP_OK || refused;   // the refusal is a status-1 reply to the call; the latch follows
    c->call_stored = stored;
    if (refused) {
      size_t n = c->call_tail ? (stored < c->call_cap ? (size_t)stored : c->call_cap) : 0;
      if (n) memcpy(c->call_tail, c->rx_msg, n);
      c->call_stored = n;
    }
    if (c->call_r) *c->call_r = r;
    if (c->call_fd && v == TG_RESP_OK) *c->call_fd = fd;
    else if (fd >= 0) close(fd);
  } else {
    if (fd >= 0) close(fd);
    if (e && e->kind == K_READ) {
      struct tg_slot *s = &c->slots[e->seq & (TG_PIPE_SLOTS - 1)];
      if (s->seq == e->seq) {
        s->status = r.status;
        atomic_store_explicit(&s->st, v == TG_RESP_OK || refused ? S_DONE : S_LOST, memory_order_release);
      }
    }
  }
  if (refused) {
    latch_refused(c, stored);
    return e ? FR_OK : TG_E_DEAD;
  }
  if (v != TG_RESP_OK) {
    latch(c, TG_CONN_PEER, "the reply to a cmd %u request breaks the contract: %s (status %u resp0 %#llx)", c->rx_cmd, why, r.status,
          (unsigned long long)r.resp0);
    return FR_BAD;
  }
  return FR_OK;
}
// Bytes on the socket while no reply is owed: nothing asked for them. Checked before a call so that they are not
// taken as its reply (one MSG_PEEK; nothing is consumed). The one exception: when the session began with a posted
// write and no reply has been read, they may be server.c's refusal of the session (server.c:192-196), which is
// read whole (by the deadline) and latches CLOSED; anything else there latches BROKEN as before. 1 when it latched.
static int rx_stray(tg_conn_t *c, uint64_t deadline) {
  if (atomic_load(&c->owed) || c->rx_have) return 0;
  char b;
  ssize_t k;
  do k = recv(c->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT); while (k < 0 && errno == EINTR);
  if (k > 0 && !c->rx_any && atomic_load(&c->first_cmd) == CMD_MMIO_WRITE) {
    if (rx_frame(c, deadline) != TG_E_DEAD) latch(c, TG_CONN_BROKEN, "bytes came that no request asked for");
    return 1;
  }
  if (k > 0) { latch(c, TG_CONN_BROKEN, "bytes came that no request asked for"); return 1; }
  if (k == 0) { latch(c, TG_CONN_CLOSED, "the peer ended the stream"); return 1; }
  if (errno != EAGAIN && errno != EWOULDBLOCK) { latch(c, TG_CONN_CLOSED, "recv failed: %s", strerror(errno)); return 1; }
  return 0;
}

// ---- calls ----
// one request and its reply, both halves held; earlier owed replies (split reads) land in their slots on the way
static int call_held(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out, uint64_t deadline) {
  uint64_t seq = ++c->next_seq;
  int s = send_msg(c, q, NULL, 0, K_CALL, seq, deadline);
  if (s) return s;
  c->call_on = 1;
  c->call_seq = seq;
  c->call_r = r;
  c->call_tail = tail;
  c->call_cap = tail ? cap : 0;
  c->call_fd = fd_out;
  c->call_done = 0;
  c->call_ok = 0;
  c->call_stored = 0;
  int rc = FR_OK;
  while (!c->call_done && rc == FR_OK) rc = rx_frame(c, deadline);
  c->call_on = 0;
  c->call_r = NULL;
  c->call_tail = NULL;
  c->call_fd = NULL;
  if (!c->call_done || !c->call_ok || rc != FR_OK) return TG_E_DEAD;
  if (tail_len) *tail_len = (size_t)c->call_stored;
  return r->status ? 1 : 0;
}
// argument checks shared by tg_call and tg_rescue_call; TG_E_INVAL before anything is touched
static int call_args(const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, int *fd_out) {
  uint64_t pay;
  const char *why;
  if (!q || !r || tg_req_check(q, &pay, &why) != TG_FORWARD || !tg_req_answered(q->cmd)) return TG_E_INVAL;
  if ((q->cmd == CMD_MAP_SYSMEM_FD) != (fd_out != NULL)) return TG_E_INVAL;
  if (q->cmd == CMD_MMIO_READ && q->arg1 && (!tail || cap < q->arg1)) return TG_E_INVAL;
  return 0;
}

int tg_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out, uint64_t deadline) {
  if (tail_len) *tail_len = 0;
  if (fd_out) *fd_out = -1;
  if (r) memset(r, 0, sizeof(*r));
  if (call_args(q, r, tail, cap, fd_out) || nb_lost(c)) return TG_E_INVAL;
  if (!grab_both(c)) return TG_E_BUSY;
  int rc = TG_E_DEAD;
  if (!latched(c) && !rx_stray(c, deadline)) rc = call_held(c, q, r, tail, cap, tail_len, fd_out, deadline);
  drop_both(c);
  return rc;
}

int tg_rescue_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, uint64_t deadline) {
  if (r) memset(r, 0, sizeof(*r));
  if (!q || (q->cmd != CMD_CFG_READ && q->cmd != CMD_CFG_WRITE) || call_args(q, r, NULL, 0, NULL) || nb_lost(c)) return TG_E_INVAL;
  if (!grab_both(c)) return TG_E_BUSY;
  int rc;
  if (!atomic_load(&c->drainable)) rc = TG_E_DEAD;
  else if (atomic_load(&c->owed) || c->rx_have || atomic_load(&c->tx_partial)) rc = TG_E_INVAL;   // drain first
  else if (rx_stray(c, deadline)) rc = TG_E_DEAD;
  else rc = call_held(c, q, r, NULL, 0, NULL, NULL, deadline);
  drop_both(c);
  return rc;
}

int tg_mmio_write(tg_conn_t *c, uint32_t bar, uint64_t off, const void *src, uint64_t len, uint64_t *sent, uint64_t deadline) {
  if (sent) *sent = 0;
  if (bar >= TG_MAX_BARS || off > UINT64_MAX - len || (len && !src) || nb_lost(c)) return TG_E_INVAL;
  if (!grab(&c->send_busy)) return TG_E_BUSY;
  int rc = 0;
  uint64_t done = 0;   // bytes of src in whole chunks
  while (rc == 0 && done < len) {
    // Before every chunk, with the send half held: the receive half, on another thread, may have latched the
    // connection during the chunk before. Then nothing more goes out.
    if (latched(c)) { rc = TG_E_DEAD; break; }
    uint64_t n = len - done < TG_MAX_PAYLOAD ? len - done : TG_MAX_PAYLOAD;
    tg_req_t q = {.cmd = CMD_MMIO_WRITE, .dev_id = 0, .bar = bar, .arg0 = off + done, .arg1 = n, .arg2 = 0};
    uint64_t pay;
    const char *why;
    // the same validation icudad applies: it cannot fail here (bar, wrap and n <= TG_MAX_PAYLOAD were checked above)
    if (tg_req_check(&q, &pay, &why) != TG_FORWARD || pay != n) { rc = TG_E_INVAL; break; }
    rc = send_msg(c, &q, (const uint8_t *)src + done, n, 0, 0, deadline);
    if (rc == 0) done += n;
  }
  if (rc == 0 && latched(c)) rc = TG_E_DEAD;   // never success once latched, even with every byte out
  if (sent) *sent = done;
  drop(&c->send_busy);
  return rc;
}

int tg_mmio_read(tg_conn_t *c, uint32_t bar, uint64_t off, void *dst, uint64_t len, uint64_t deadline) {
  if (bar >= TG_MAX_BARS || off > UINT64_MAX - len || (len && !dst) || nb_lost(c)) return TG_E_INVAL;
  if (!grab_both(c)) return TG_E_BUSY;
  // Both halves are held for the whole loop, so only its own chunks can latch the connection, and a chunk that
  // latches returns nonzero, which ends the loop: no chunk is sent after a latch.
  int rc = latched(c) || rx_stray(c, deadline) ? TG_E_DEAD : 0;
  for (uint64_t done = 0; rc == 0 && done < len;) {
    uint64_t n = len - done < TG_MAX_PAYLOAD ? len - done : TG_MAX_PAYLOAD;
    tg_req_t q = {.cmd = CMD_MMIO_READ, .dev_id = 0, .bar = bar, .arg0 = off + done, .arg1 = n, .arg2 = 0};
    tg_resp_t r;
    size_t got = 0;
    rc = call_held(c, &q, &r, (uint8_t *)dst + done, (size_t)n, &got, NULL, deadline);
    if (rc == 0 && got != n) { latch(c, TG_CONN_PEER, "an MMIO_READ chunk came short"); rc = TG_E_DEAD; }
    done += n;
  }
  drop_both(c);
  return rc;
}

int tg_read_issue(tg_conn_t *c, uint32_t bar, uint64_t off, uint32_t len, tg_tok_t *tok, uint64_t deadline) {
  if (!tok || len < 1 || len > 8 || bar >= TG_MAX_BARS || off > UINT64_MAX - len) return TG_E_INVAL;
  tok->seq = 0;
  if (nb_lost(c)) return TG_E_INVAL;
  if (!grab(&c->send_busy)) return TG_E_BUSY;
  // one message at most: the loop looks for a free slot and sends once (or stops at TG_E_FULL, nothing sent)
  int rc = latched(c) ? TG_E_DEAD : TG_E_FULL;
  for (int i = 0; rc == TG_E_FULL && i < TG_PIPE_SLOTS; i++) {
    int k = (int)((c->next_rd + (uint64_t)i) % TG_PIPE_SLOTS);
    struct tg_slot *s = &c->slots[k];
    if (atomic_load_explicit(&s->st, memory_order_acquire) != S_FREE) continue;
    uint64_t t = ((c->next_rd + 1) << 6) | (uint64_t)k;
    s->seq = t;
    s->len = len;
    s->status = 0;
    memset(s->val, 0, sizeof(s->val));
    atomic_store_explicit(&s->st, S_ISSUED, memory_order_release);
    tg_req_t q = {.cmd = CMD_MMIO_READ, .dev_id = 0, .bar = bar, .arg0 = off, .arg1 = len, .arg2 = 0};
    rc = send_msg(c, &q, NULL, 0, K_READ, t, deadline);
    if (rc == 0) { c->next_rd++; tok->seq = t; }
    else if (rc == TG_E_FULL || (!atomic_load(&c->tx_partial) && c->tx_hdr_sent == 0)) {
      atomic_store(&s->st, S_FREE);   // nothing went out for it
      if (rc == TG_E_FULL) break;
    }
  }
  drop(&c->send_busy);
  return rc;
}

int tg_read_take(tg_conn_t *c, tg_tok_t tok, void *dst, uint32_t len, uint64_t deadline) {
  if (!dst || len < 1 || len > 8 || tok.seq == 0 || nb_lost(c)) return TG_E_INVAL;
  if (!grab(&c->recv_busy)) return TG_E_BUSY;
  struct tg_slot *s = &c->slots[tok.seq & (TG_PIPE_SLOTS - 1)];
  int rc;
  int st = atomic_load_explicit(&s->st, memory_order_acquire);
  if (st == S_FREE || s->seq != tok.seq || s->len != len) rc = TG_E_INVAL;   // never issued, taken already, or reused
  else if (latched(c)) rc = TG_E_DEAD;
  else {
    rc = FR_OK;
    // a latch from the send half (another thread) stops it at the next reply boundary, as it stops a write
    while (atomic_load_explicit(&s->st, memory_order_acquire) == S_ISSUED && rc == FR_OK && !latched(c)) rc = rx_frame(c, deadline);
    st = atomic_load_explicit(&s->st, memory_order_acquire);
    if (st == S_DONE) {
      memcpy(dst, s->val, len);
      rc = s->status ? 1 : 0;
      atomic_store_explicit(&s->st, S_FREE, memory_order_release);
    } else rc = TG_E_DEAD;   // latched: its own reply, or one before it, broke
  }
  drop(&c->recv_busy);
  return rc;
}

int tg_conn_drain(tg_conn_t *c, const void *payload, uint64_t plen, uint64_t deadline) {
  if (nb_lost(c)) return TG_E_INVAL;
  if (!grab_both(c)) return TG_E_BUSY;
  int rc = 0;
  if (!atomic_load(&c->drainable)) rc = TG_E_DEAD;
  else if (atomic_load(&c->tx_partial)) {
    if (c->tx_pay_sent < c->tx_pay_len && (!payload || plen != c->tx_pay_len)) rc = TG_E_INVAL;
    else if (tx_run(c, payload, deadline)) rc = TG_E_DEAD;
  }
  // every owed reply read and dropped; one out of contract (PEER) is still read whole, so the drain goes on
  while (rc == 0 && (atomic_load(&c->owed) || c->rx_have)) rc = rx_frame(c, deadline) == TG_E_DEAD ? TG_E_DEAD : 0;
  if (rc == 0 && rx_stray(c, deadline)) rc = TG_E_DEAD;
  drop_both(c);
  return rc;
}

int tg_conn_progress(tg_conn_t *c, tg_progress_t *p) {
  memset(p, 0, sizeof(*p));
  if (!grab_both(c)) return TG_E_BUSY;
  p->state = atomic_load(&c->state);
  p->owed = atomic_load(&c->owed);
  p->send_partial = atomic_load(&c->tx_partial);
  if (p->send_partial) {
    p->send_req = c->tx_q;
    p->send_payload_left = c->tx_pay_len - c->tx_pay_sent;
    p->send_left = (sizeof(tg_req_t) - c->tx_hdr_sent) + p->send_payload_left;
  }
  p->recv_have = rx_progress(c);
  p->recv_left = !c->rx_have ? 0 : c->rx_whole ? c->rx_left : TG_TAIL_UNKNOWN;
  p->drainable = atomic_load(&c->drainable);
  p->eintr = atomic_load(&c->n_eintr);
  drop_both(c);
  return 0;
}

// ---- pipelining (tg_conn.h: tg_send_batch, tg_take_reply) ----
_Static_assert(TG_BATCH_N < TG_OWED_MAX, "a batch's answered requests fit in the owed queue");

int tg_send_batch(tg_conn_t *c, const tg_req_t *q, const void *const *payload, unsigned n, unsigned *sent, uint64_t deadline) {
  if (sent) *sent = 0;
  if (!q || n == 0 || n > TG_BATCH_N) return TG_E_INVAL;
  uint64_t start[TG_BATCH_N + 1], pl[TG_BATCH_N];
  unsigned answered = 0;
  start[0] = 0;
  for (unsigned i = 0; i < n; i++) {
    const char *why;
    if (tg_req_check(&q[i], &pl[i], &why) != TG_FORWARD || (pl[i] && (!payload || !payload[i]))) return TG_E_INVAL;
    if (pl[i] > TG_BATCH_MAX) return TG_E_INVAL;
    start[i + 1] = start[i] + sizeof(tg_req_t) + pl[i];
    if (start[i + 1] > TG_BATCH_MAX) return TG_E_INVAL;
    answered += tg_req_answered(q[i].cmd);
  }
  if (nb_lost(c)) return TG_E_INVAL;
  if (!grab(&c->send_busy)) return TG_E_BUSY;
  int rc = 0;
  uint64_t t = atomic_load_explicit(&c->tail, memory_order_relaxed);
  if (latched(c)) rc = TG_E_DEAD;
  else if (t - atomic_load_explicit(&c->head, memory_order_acquire) + answered > TG_OWED_MAX) rc = TG_E_FULL;
  if (rc) { drop(&c->send_busy); return rc; }
  uint8_t buf[TG_BATCH_MAX];
  struct tg_owed *ent[TG_BATCH_N];
  int set_first = atomic_load(&c->first_cmd) < 0;
  for (unsigned i = 0; i < n; i++) {
    memcpy(buf + start[i], &q[i], sizeof(tg_req_t));
    if (pl[i]) memcpy(buf + start[i] + sizeof(tg_req_t), payload[i], (size_t)pl[i]);
    ent[i] = NULL;
    if (!tg_req_answered(q[i].cmd)) continue;
    struct tg_owed *e = &c->ring[t % TG_OWED_MAX];   // queued before the send, as send_msg queues
    e->q = q[i];
    e->seq = ++c->next_seq;
    e->kind = K_CALL;
    e->first = (uint8_t)(set_first && i == 0);
    atomic_store_explicit(&e->dead, 0, memory_order_relaxed);
    atomic_fetch_add(&c->owed, 1);
    atomic_store_explicit(&c->tail, ++t, memory_order_release);
    ent[i] = e;
  }
  if (set_first) atomic_store(&c->first_cmd, q[0].cmd);
  // the whole batch as one message in tx_*, so that progress and the drain see a cut exactly as for one message
  atomic_store(&c->tx_partial, 1);
  uint64_t off = 0, total = start[n];
  int st = 0;   // 0 out whole, 1 the deadline passed, -1 the socket failed (latched CLOSED)
  while (off < total) {
    ssize_t k = tx_some(c, buf + off, (size_t)(total - off), deadline);
    if (k <= 0) { st = k == 0 ? 1 : -1; break; }
    off += (uint64_t)k;
  }
  unsigned whole = 0;
  while (whole < n && start[whole + 1] <= off) whole++;
  if (sent) *sent = whole;
  if (st == 0) {
    atomic_store(&c->tx_partial, 0);
  } else {
    // the requests after the cut never went out: their owed entries are dead, passed over by the receiver
    unsigned from = off > start[whole] ? whole + 1 : whole;
    for (unsigned i = from; i < n; i++)
      if (ent[i]) { atomic_store_explicit(&ent[i]->dead, 1, memory_order_release); atomic_fetch_sub(&c->owed, 1); }
    if (off == start[whole]) {   // on a boundary: nothing of q[whole] went out
      atomic_store(&c->tx_partial, 0);
      if (whole == 0 && set_first) atomic_store(&c->first_cmd, -1);
      if (st > 0) latch(c, TG_CONN_LATE, "a send waited past its deadline with nothing of it sent (cmd %u)", q[whole].cmd);
    } else {   // q[whole] is cut: the engine's tx state says where, as for any message
      uint64_t in = off - start[whole];
      c->tx_q = q[whole];
      c->tx_hdr_sent = in < sizeof(tg_req_t) ? in : sizeof(tg_req_t);
      c->tx_pay_len = pl[whole];
      c->tx_pay_sent = in > sizeof(tg_req_t) ? in - sizeof(tg_req_t) : 0;
      if (st > 0)
        latch(c, TG_CONN_DESYNC, "a send stopped at its deadline mid-message: %llu of %llu bytes of a cmd %u request sent",
              (unsigned long long)in, (unsigned long long)(sizeof(tg_req_t) + pl[whole]), q[whole].cmd);
    }
    rc = TG_E_DEAD;
  }
  if (rc == 0 && latched(c)) rc = TG_E_DEAD;
  drop(&c->send_busy);
  return rc;
}

int tg_take_reply(tg_conn_t *c, tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out, uint64_t deadline) {
  if (tail_len) *tail_len = 0;
  if (fd_out) *fd_out = -1;
  if (r) memset(r, 0, sizeof(*r));
  // No O_NONBLOCK tripwire here (one fcntl per reply, which on a pipelined burst cost as much as the reads): this call
  // only receives, and every receive is recvmsg(MSG_DONTWAIT), which macOS honours on a blocking socket too (only a
  // send ignores it, tg_conn_init), each wait a poll bounded by the deadline. Nothing here can block past it.
  if (!q || !r) return TG_E_INVAL;
  if (!grab(&c->recv_busy)) return TG_E_BUSY;
  int rc = TG_E_DEAD;
  struct tg_owed *e = latched(c) || c->rx_have ? NULL : rx_match(c);
  if (!latched(c) && !c->rx_have) {
    if (!e || e->kind != K_CALL) rc = TG_E_INVAL;   // nothing owed, or a split read is next
    else {
      *q = e->q;
      if ((q->cmd == CMD_MAP_SYSMEM_FD && !fd_out) || (q->cmd == CMD_MMIO_READ && q->arg1 && (!tail || cap < q->arg1))) rc = TG_E_INVAL;
      else {
        int fd = -1;
        c->call_on = 1;
        c->call_seq = e->seq;
        c->call_r = r;
        c->call_tail = tail;
        c->call_cap = tail ? cap : 0;
        c->call_fd = &fd;
        c->call_done = 0;
        c->call_ok = 0;
        c->call_stored = 0;
        int fr = FR_OK;
        while (!c->call_done && fr == FR_OK) fr = rx_frame(c, deadline);
        c->call_on = 0;
        c->call_r = NULL;
        c->call_tail = NULL;
        c->call_fd = NULL;
        if (c->call_done && c->call_ok && fr == FR_OK) {
          if (tail_len) *tail_len = (size_t)c->call_stored;
          if (fd_out) *fd_out = fd;
          else if (fd >= 0) close(fd);
          rc = r->status ? 1 : 0;
        } else if (fd >= 0) close(fd);
      }
    }
  }
  drop(&c->recv_busy);
  return rc;
}

int tg_take_ready(tg_conn_t *c, tg_reply_t *out, unsigned max, uint8_t *buf, size_t cap) {
  if (!out || !buf || cap < sizeof(tg_resp_t)) return TG_E_INVAL;
  if (!grab(&c->recv_busy)) return TG_E_BUSY;
  int rc = 0;
  // only on a boundary, in step, past the session's first reply (only that one can be server.c's refusal)
  if (latched(c) || c->rx_have || !c->rx_any || !max) { drop(&c->recv_busy); return latched(c) ? TG_E_DEAD : 0; }
  ssize_t k;
  do k = recv(c->fd, buf, cap, MSG_PEEK | MSG_DONTWAIT); while (k < 0 && errno == EINTR);
  if (k < (ssize_t)sizeof(tg_resp_t)) { drop(&c->recv_busy); return 0; }   // nothing whole yet, or the socket's news: the take sees it
  uint64_t t = atomic_load_explicit(&c->tail, memory_order_acquire), h = atomic_load_explicit(&c->head, memory_order_relaxed);
  uint64_t off = 0, last = h;
  unsigned n = 0;
  for (; h < t && n < max; h++) {
    struct tg_owed *e = &c->ring[h % TG_OWED_MAX];
    if (atomic_load_explicit(&e->dead, memory_order_acquire)) continue;   // never went out: passed over, as rx_match does
    if (e->kind != K_CALL || e->q.cmd == CMD_MAP_SYSMEM_FD || (uint64_t)k - off < sizeof(tg_resp_t)) break;
    tg_resp_t r;
    memcpy(&r, buf + off, sizeof(r));
    uint64_t tail;
    int want;
    const char *why;
    if (tg_resp_check(&e->q, &r, 0, &tail, &want, &why) != TG_RESP_OK || want || tail > (uint64_t)k - off - sizeof(tg_resp_t)) break;
    out[n].q = e->q;
    out[n].r = r;
    out[n].tail = buf + off + sizeof(tg_resp_t);
    out[n].tail_len = (size_t)tail;
    off += sizeof(tg_resp_t) + tail;
    n++;
    last = h + 1;
  }
  if (!n) { drop(&c->recv_busy); return 0; }
  // exactly those bytes, which are in the socket (the peek saw them, and this half is the only reader)
  uint64_t got = 0;
  int fds = 0;
  while (got < off) {
    union { char b[CMSG_SPACE(TG_RX_FDS * sizeof(int))]; struct cmsghdr align; } cb;
    struct iovec iov = {.iov_base = buf + got, .iov_len = (size_t)(off - got)};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof(cb.b)};
    ssize_t g = recvmsg(c->fd, &m, MSG_DONTWAIT);
    if (g < 0 && errno == EINTR) { atomic_fetch_add(&c->n_eintr, 1); continue; }
    if (g >= 0 && m.msg_controllen > 0) {
      take_fds(c, &m);
      fds += c->rx_nfds + c->rx_ctrunc;
      close_rx_fds(c);
      c->rx_ctrunc = 0;
    }
    if (g <= 0) {   // cannot happen with the bytes peeked; if it does, the stream is mid-reply for good
      latch(c, TG_CONN_BROKEN, "a burst of replies peeked whole could not be read (%s)", g < 0 ? strerror(errno) : "end of file");
      drop(&c->recv_busy);
      return TG_E_DEAD;
    }
    got += (uint64_t)g;
  }
  atomic_store_explicit(&c->head, last, memory_order_release);
  atomic_fetch_sub(&c->owed, n);
  if (fds) { latch(c, TG_CONN_PEER, "the reply to a cmd %u request breaks the contract: a descriptor on a reply that carries none", out[0].q.cmd); rc = TG_E_DEAD; }
  else rc = (int)n;
  drop(&c->recv_busy);
  return rc;
}
