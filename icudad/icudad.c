// icudad, phase 0: a pass-through proxy for the TinyGPU socket protocol. It is the upstream server's only client and
// keeps that connection for its whole life; drivers connect to icudad's own socket, one at a time, and further
// clients wait in its accept queue. Bytes are forwarded verbatim in both directions, fds included. It parses only
// enough to frame each message (common/tg.h), and logs every CFG_WRITE to PCI_COMMAND and every MAP_SYSMEM(_FD),
// which phase 1 turns into bus-master and DMA tracking.
//
// Two threads, one per direction, each blocking on its own source, so neither direction can stall the other:
//   main      accept a client, forward its requests upstream, and on its end wait until every reply it is owed has
//             come back (and been dropped), so the next client starts on a clean message boundary;
//   upstream  read replies for the whole life of the process, frame them against the FIFO of answered requests the
//             main thread has sent, and forward them to the current client, or drop them if it is gone.
// The upstream connection ending, or any send to it failing, closes the client and exits 1.
//
// Two shapes of the sending side are kept on purpose:
//   - a request is forwarded only once it has arrived whole and passed tg_req_check (common/tg.h: server.c's
//     commands only, lengths and indexes in range, nothing that wraps), so a client that dies mid-message leaves
//     nothing of it upstream; commands server.c does not handle are answered here, as server.c would. And a header
//     never ends a large send: server.c reads a header with one recv() and drops the client if it is short. Small
//     requests are coalesced into sends of at most STAGE bytes; a large one goes header alone, then its payload.
//   - a reply that carries a descriptor goes to the client as one 17-byte sendmsg with the fd attached, as server.c
//     sends it: the client's recvmsg (pci_tinygpu.c rpc()) fails on anything but exactly 17 bytes.
//
// --readonly: only CFG_READ, MAP_BAR and MMIO_READ are forwarded (tg_cmd_readonly, common/tg.h, which cites the
// server.c and dext lines showing that none of the three writes to the device; MAP_BAR is server.c:205-207 ->
// map_bar :121-127, one IOConnectMapMemory64 into the server's own task). Any other command, posted writes and
// commands server.c does not handle included, drops the client as soon as its header is whole: nothing of that
// message is forwarded, and nothing after it. Only in this mode, and only with ICUDAD_REAL_READONLY_OK=1 in the
// environment as well, may the upstream be the real server's socket; the listen path never may.
#include "../common/tg.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define STAGE 2048          // coalesced request sends stay below the unix socket's send low-water mark
#define CBUF (256 << 10)    // client read buffer
#define UBUF (1 << 20)      // upstream read buffer
#define FIFO_CAP 65536      // answered requests in flight; the sender waits when it is full
#define MAX_FDS 16

static int g_up = -1, g_lis = -1;
static const char *g_listen_path;
static int g_readonly;   // --readonly: forward tg_cmd_readonly commands only

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
// what tg_resp_check needs of each request; `first`: the first request forwarded on the upstream connection (the
// only one server.c may answer with its refusal, server.c:192-196)
static struct { uint8_t cmd, first; uint32_t bar; uint64_t arg0, arg1; } g_fifo[FIFO_CAP];
static uint64_t g_fifo_head, g_fifo_tail;   // entries [head, tail)
static int g_client = -1, g_client_alive;
static unsigned g_session;
// per-session counters, printed when the client goes
static unsigned long g_n_req, g_n_posted, g_n_cmdreg, g_n_map, g_n_mapfd, g_n_dropped, g_n_cut, g_n_refused, g_n_unknown;

static void say(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "icudad: ");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

static void upstream_lost(const char *why) {
  say("upstream lost (%s); closing the client and exiting", why);
  pthread_mutex_lock(&g_mu);
  if (g_client >= 0) shutdown(g_client, SHUT_RDWR);
  pthread_mutex_unlock(&g_mu);
  if (g_listen_path) unlink(g_listen_path);
  _exit(1);
}

static void cloexec(int fd) {
  int fl = fcntl(fd, F_GETFD);
  if (fl != -1) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static void up_send(const void *buf, size_t len) {
  if (tg_send_all(g_up, buf, len)) upstream_lost(strerror(errno));
}

// ---- main thread: client -> upstream ----

static uint8_t g_stage[STAGE];
static size_t g_stage_len;
static void stage_flush(void) {
  if (g_stage_len) up_send(g_stage, g_stage_len);
  g_stage_len = 0;
}
static void stage_put(const void *p, size_t n) { memcpy(g_stage + g_stage_len, p, n); g_stage_len += n; }

static void fifo_push(const tg_req_t *q, int first) {
  pthread_mutex_lock(&g_mu);
  if (g_fifo_tail - g_fifo_head == FIFO_CAP) {
    // the requests behind the oldest entries may still be staged: send them, or their replies never come
    pthread_mutex_unlock(&g_mu);
    stage_flush();
    pthread_mutex_lock(&g_mu);
    while (g_fifo_tail - g_fifo_head == FIFO_CAP) pthread_cond_wait(&g_cv, &g_mu);
  }
  g_fifo[g_fifo_tail % FIFO_CAP].cmd = q->cmd;
  g_fifo[g_fifo_tail % FIFO_CAP].first = (uint8_t)first;
  g_fifo[g_fifo_tail % FIFO_CAP].bar = q->bar;
  g_fifo[g_fifo_tail % FIFO_CAP].arg0 = q->arg0;
  g_fifo[g_fifo_tail % FIFO_CAP].arg1 = q->arg1;
  g_fifo_tail++;
  pthread_mutex_unlock(&g_mu);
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

// One whole, validated request goes upstream: header (always from hdr) and payload (pay bytes at payload). Small
// ones are coalesced into the stage; a large one goes header alone, then its payload, so no header ends a large send.
static void forward_whole(const tg_req_t *q, const uint8_t *payload, size_t pay) {
  static int forwarded;   // main thread only: anything forwarded upstream yet
  int first = !forwarded;
  forwarded = 1;
  note_request(q);
  if (tg_req_answered(q->cmd)) fifo_push(q, first);
  if (sizeof(*q) + pay <= STAGE) {
    if (g_stage_len + sizeof(*q) + pay > STAGE) stage_flush();
    stage_put(q, sizeof(*q));
    stage_put(payload, pay);
  } else {
    stage_flush();
    up_send(q, sizeof(*q));
    up_send(payload, pay);
  }
}

// A command server.c does not handle gets what server.c would give it (status 1, resp0 0, server.c:249-252),
// from icudad, in its place in the reply stream: everything sent before it is answered first. No payload is
// consumed, so whatever follows is parsed, validated and tracked as the next request, as server.c would read it.
static int answer_unknown(int cfd, const tg_req_t *q) {
  g_n_unknown++;
  say("command %u is not one server.c handles; answered status 1 here, nothing forwarded", q->cmd);
  stage_flush();
  pthread_mutex_lock(&g_mu);
  while (g_fifo_head != g_fifo_tail) pthread_cond_wait(&g_cv, &g_mu);
  int alive = g_client_alive;
  pthread_mutex_unlock(&g_mu);
  tg_resp_t r = {.status = 1, .resp0 = 0, .resp1 = 0};
  return alive && tg_send_all(cfd, &r, sizeof(r)) == 0 ? 0 : -1;
}

// THE RULES, in this order: nothing goes upstream unless it is a whole, valid, allowlisted request; icudad never
// rewrites content; when in doubt the client is dropped. Every request passes tg_req_check, once, as soon as its
// 33-byte header is in hand and before any arithmetic on its fields; there is no path around it. A request still
// arriving is held here, so a client that dies mid-message leaves nothing of it upstream.
static uint8_t *g_msg;      // the payload of the request being received
static size_t g_msg_cap;
// 0 when the client ended its side (end of file), -1 on an error or a refused request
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
    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { rc = n == 0 ? 0 : -1; break; }
    for (uint8_t *p = buf, *end = buf + n; p < end;) {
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
          stage_flush();
          rc = -1;
          goto out;
        }
        if (v == TG_REFUSE) {
          say("refusing a request (cmd %u bar %u arg0 %#llx arg1 %#llx): %s; dropping the client, nothing of it forwarded",
              q.cmd, q.bar, (unsigned long long)q.arg0, (unsigned long long)q.arg1, why);
          g_n_refused++;
          stage_flush();
          rc = -1;
          goto out;
        }
        hlen = 0;
        if (v == TG_UNKNOWN) {
          if (answer_unknown(cfd, &q)) { rc = -1; goto out; }
          continue;
        }
        checked = 1;
        plen = 0;
      }
      // the payload: pay - plen bytes still to come, both <= TG_MAX_PAYLOAD
      size_t avail = (size_t)(end - p);
      if (plen == 0 && avail >= pay) {   // whole in this read: straight from it
        forward_whole(&q, p, (size_t)pay);
        p += pay;
        checked = 0;
        continue;
      }
      if (g_msg_cap < pay) {
        free(g_msg);
        g_msg_cap = (size_t)pay;
        if (!(g_msg = malloc(g_msg_cap))) { say("out of memory for a %llu-byte payload", (unsigned long long)pay); exit(1); }
      }
      size_t take = pay - plen < (uint64_t)avail ? (size_t)(pay - plen) : avail;
      memcpy(g_msg + plen, p, take);
      plen += take;
      p += take;
      if (plen == pay) { forward_whole(&q, g_msg, (size_t)pay); checked = 0; }
    }
    stage_flush();
  }
  if (hlen || checked) {
    g_n_cut++;
    say("client cut a message after %llu of %llu bytes; dropped, nothing of it was forwarded",
        (unsigned long long)(checked ? sizeof(hdr) + plen : hlen), (unsigned long long)(checked ? sizeof(hdr) + pay : sizeof(hdr)));
  }
out:
  // a buffer grown for a bulk write is not kept for the next client
  if (g_msg_cap > (1u << 20)) { free(g_msg); g_msg = NULL; g_msg_cap = 0; }
  return rc;
}

// ---- upstream thread: upstream -> client ----

static int client_fd_now(void) {
  pthread_mutex_lock(&g_mu);
  int fd = g_client_alive ? g_client : -1;
  pthread_mutex_unlock(&g_mu);
  return fd;
}
static void client_gone(void) {
  pthread_mutex_lock(&g_mu);
  g_client_alive = 0;
  pthread_mutex_unlock(&g_mu);
}
static void to_client(const void *buf, size_t len) {
  if (!len) return;
  int fd = client_fd_now();
  if (fd < 0) { g_n_dropped += len; return; }
  if (tg_send_all(fd, buf, len)) { client_gone(); g_n_dropped += len; }
}
static void to_client_fd(const tg_resp_t *r, int pass) {
  int fd = client_fd_now();
  if (fd < 0) { g_n_dropped += sizeof(*r); return; }
  char cbuf[CMSG_SPACE(sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  struct iovec iov = {.iov_base = (void *)r, .iov_len = sizeof(*r)};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  if (pass >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass, sizeof(int));
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, 0); while (n < 0 && errno == EINTR);
  if (n == (ssize_t)sizeof(*r)) return;
  if (n > 0) to_client((const char *)r + n, sizeof(*r) - (size_t)n);   // not expected for 17 bytes; keep the stream whole
  else { client_gone(); g_n_dropped += sizeof(*r); }
}

static void *upstream_main(void *arg) {
  (void)arg;
  static uint8_t buf[UBUF];
  int fds[MAX_FDS], nfds = 0;
  uint8_t rhdr[sizeof(tg_resp_t)];
  size_t rhave = 0;
  int in_frame = 0;          // an entry is being answered: cmd/arg1 below are its
  uint8_t cmd = 0, first = 0;
  uint32_t bar = 0;
  uint64_t arg0 = 0, arg1 = 0, tail_left = 0;
  for (;;) {
    char cbuf[CMSG_SPACE(MAX_FDS * sizeof(int))];
    struct iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    ssize_t n = recvmsg(g_up, &msg, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n == 0) upstream_lost("end of file");
    if (n < 0) upstream_lost(strerror(errno));
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
        for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
          int f;
          memcpy(&f, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
          int fl = fcntl(f, F_GETFD);   // close-on-exec at once, as common/tg_conn does
          if (fl != -1) fcntl(f, F_SETFD, fl | FD_CLOEXEC);
          if (nfds < MAX_FDS) fds[nfds++] = f; else close(f);
        }
    if (msg.msg_flags & MSG_CTRUNC) say("upstream sent more descriptors than fit; some were dropped");

    uint8_t *seg = buf;      // start of the bytes of this read not yet forwarded
    unsigned long done = 0;  // frames finished in this read, popped after they are flushed
    for (uint8_t *p = buf, *end = buf + n; p < end;) {
      if (!in_frame) {
        pthread_mutex_lock(&g_mu);
        uint64_t at = g_fifo_head + done;
        int have_entry = at < g_fifo_tail;
        if (have_entry) {
          cmd = g_fifo[at % FIFO_CAP].cmd;
          first = g_fifo[at % FIFO_CAP].first;
          bar = g_fifo[at % FIFO_CAP].bar;
          arg0 = g_fifo[at % FIFO_CAP].arg0;
          arg1 = g_fifo[at % FIFO_CAP].arg1;
        }
        pthread_mutex_unlock(&g_mu);
        if (!have_entry) upstream_lost("a reply came that no request asked for (the stream is out of step)");
        in_frame = 1;
        rhave = 0;
        tail_left = 0;
      }
      if (rhave < sizeof(rhdr)) {
        // the reply header: held until whole, and forwarded from here when it straddles reads or carries an fd
        size_t take = sizeof(rhdr) - rhave < (size_t)(end - p) ? sizeof(rhdr) - rhave : (size_t)(end - p);
        int straddles = rhave > 0 || take < sizeof(rhdr);
        if (straddles) { to_client(seg, (size_t)(p - seg)); seg = p + take; }
        memcpy(rhdr + rhave, p, take);
        rhave += take;
        p += take;
        if (rhave < sizeof(rhdr)) break;
        tg_resp_t r;
        memcpy(&r, rhdr, sizeof(r));
        // THE reply check (common/tg.h). icudad acts on only two of its outcomes, as before it: a tail no length
        // implies (an error message over TG_MAX_ERRMSG) ends it below, and a reply no request asked for ended it
        // above. Anything else out of contract is logged and forwarded as framed; the client's own tg_resp_check
        // refuses it. Ending on more would close the upstream, which may have bus mastering on: that policy is
        // phase 1's (design.zh-TW.md, decided 2).
        tg_req_t aq = {.cmd = cmd, .bar = bar, .arg0 = arg0, .arg1 = arg1};
        uint64_t tl;
        int want_fd;
        const char *why;
        int verdict = tg_resp_check(&aq, &r, first, &tl, &want_fd, &why);
        if (want_fd) {
          if (!straddles) to_client(seg, (size_t)(p - sizeof(rhdr) - seg));
          int pass = -1;
          if (nfds) { pass = fds[0]; memmove(fds, fds + 1, (size_t)--nfds * sizeof(int)); }
          else say("MAP_SYSMEM_FD reply came without a descriptor");
          to_client_fd(&r, pass);
          if (pass >= 0) close(pass);
          seg = p;
        } else if (straddles) to_client(rhdr, sizeof(rhdr));
        if (cmd == CMD_MAP_SYSMEM_FD || cmd == CMD_MAP_SYSMEM)
          say("%s -> status %u, %llu bytes, index %llu", cmd == CMD_MAP_SYSMEM_FD ? "MAP_SYSMEM_FD" : "MAP_SYSMEM", r.status,
              (unsigned long long)r.resp0, (unsigned long long)r.resp1);
        if (tl == TG_TAIL_UNKNOWN) upstream_lost("an error reply with an implausible message length (the stream is out of step)");
        if (verdict == TG_RESP_REFUSED)
          say("upstream refused the session (server.c:192-196, no driver): its message is forwarded to the client as framed");
        else if (verdict != TG_RESP_OK)
          say("upstream reply to command %u is out of contract (%s; status %u resp0 %#llx); forwarded as framed", cmd, why, r.status,
              (unsigned long long)r.resp0);
        tail_left = tl;
        rhave = sizeof(rhdr);
      } else {
        size_t take = tail_left < (uint64_t)(end - p) ? (size_t)tail_left : (size_t)(end - p);
        tail_left -= take;
        p += take;
      }
      if (rhave == sizeof(rhdr) && !tail_left) { in_frame = 0; done++; }
    }
    to_client(seg, (size_t)(buf + n - seg));
    if (done) {
      pthread_mutex_lock(&g_mu);
      g_fifo_head += done;
      pthread_cond_broadcast(&g_cv);
      pthread_mutex_unlock(&g_mu);
    }
  }
  return NULL;
}

static void on_term(int sig) {
  (void)sig;
  if (g_listen_path) unlink(g_listen_path);
  _exit(0);
}

static void usage(void) {
  fprintf(stderr, "usage: icudad [--readonly] --listen PATH --upstream PATH   (or ICUDAD_LISTEN / ICUDAD_UPSTREAM)\n");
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
  // checked here, before anything touches either path; tg_connect and tg_listen check again. The upstream alone may
  // be the real socket, and only with --readonly AND ICUDAD_REAL_READONLY_OK=1; the listen path never may.
  int up_real = tg_is_real_socket(upath), real_ok = up_real && tg_real_readonly_ok(g_readonly);
  if ((up_real && !real_ok) || tg_is_real_socket(lpath)) {
    say("refusing: %s is the real TinyGPU server's socket; iCuda phase 0 never touches it%s",
        tg_is_real_socket(lpath) ? lpath : upath,
        tg_is_real_socket(lpath) ? "" : " (only --readonly with " TG_REAL_READONLY_ENV "=1 may use it as upstream)");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  if (real_ok) say("readonly: upstream %s is the real server's socket; allowed by --readonly and " TG_REAL_READONLY_ENV "=1", upath);
  if ((g_up = real_ok ? tg_connect_unguarded(upath) : tg_connect(upath)) < 0) return 1;
  if ((g_lis = tg_listen(lpath, 16)) < 0) return 1;
  cloexec(g_up);
  cloexec(g_lis);
  g_listen_path = lpath;
  signal(SIGTERM, on_term);
  signal(SIGINT, on_term);
  say("listening on %s, upstream %s%s", lpath, upath, g_readonly ? " (readonly: CFG_READ, MAP_BAR, MMIO_READ only)" : "");

  pthread_t th;
  if (pthread_create(&th, NULL, upstream_main, NULL)) { say("pthread_create failed"); return 1; }

  for (;;) {
    int cfd = accept(g_lis, NULL, NULL);
    if (cfd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; say("accept: %s", strerror(errno)); return 1; }
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    cloexec(cfd);
    tg_sockbuf(cfd);
    pthread_mutex_lock(&g_mu);
    g_session++;
    g_client = cfd;
    g_client_alive = 1;
    g_n_req = g_n_posted = g_n_cmdreg = g_n_map = g_n_mapfd = g_n_dropped = g_n_cut = g_n_refused = g_n_unknown = 0;
    pthread_mutex_unlock(&g_mu);
    say("client %u connected", g_session);

    int ended = serve_client(cfd);

    // Replies still owed to this client come back before anyone else gets a byte. A client that only ended its
    // sending side (end of file: a half-close, or a process that died) is still sent them, as server.c would have;
    // to a dead one the send fails and the rest is dropped. After an error or a refused request they are dropped.
    pthread_mutex_lock(&g_mu);
    if (ended != 0) g_client_alive = 0;
    unsigned long owed = (unsigned long)(g_fifo_tail - g_fifo_head);
    while (g_fifo_head != g_fifo_tail) pthread_cond_wait(&g_cv, &g_mu);
    g_client = -1;
    pthread_mutex_unlock(&g_mu);
    close(cfd);
    say("client %u gone: %lu requests (%lu posted), %lu PCI_COMMAND writes, %lu MAP_SYSMEM_FD, %lu MAP_SYSMEM, "
        "%lu replies owed at the end, %lu reply bytes dropped, %lu cut messages dropped, %lu refused, %lu unknown commands answered",
        g_session, g_n_req, g_n_posted, g_n_cmdreg, g_n_mapfd, g_n_map, owed, g_n_dropped, g_n_cut, g_n_refused, g_n_unknown);
  }
}
