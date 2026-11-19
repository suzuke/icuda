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
//   - a request header is never forwarded until all 33 bytes are in hand, and never ends a large send: server.c
//     reads a header with one recv() and drops the client if it is short, so a header split across sends could end
//     the session. Small requests are coalesced into sends of at most STAGE bytes; a large payload goes header
//     alone, then the payload streamed as it arrives.
//   - a reply that carries a descriptor goes to the client as one 17-byte sendmsg with the fd attached, as server.c
//     sends it: the client's recvmsg (pci_tinygpu.c rpc()) fails on anything but exactly 17 bytes.
#include "../common/tg.h"
#include <errno.h>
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

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static struct { uint8_t cmd; uint64_t arg1; } g_fifo[FIFO_CAP];
static uint64_t g_fifo_head, g_fifo_tail;   // entries [head, tail)
static int g_client = -1, g_client_alive;
static unsigned g_session;
// per-session counters, printed when the client goes
static unsigned long g_n_req, g_n_posted, g_n_cmdreg, g_n_map, g_n_mapfd, g_n_dropped, g_n_padded;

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

static void fifo_push(const tg_req_t *q) {
  pthread_mutex_lock(&g_mu);
  if (g_fifo_tail - g_fifo_head == FIFO_CAP) {
    // the requests behind the oldest entries may still be staged: send them, or their replies never come
    pthread_mutex_unlock(&g_mu);
    stage_flush();
    pthread_mutex_lock(&g_mu);
    while (g_fifo_tail - g_fifo_head == FIFO_CAP) pthread_cond_wait(&g_cv, &g_mu);
  }
  g_fifo[g_fifo_tail % FIFO_CAP].cmd = q->cmd;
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

static void serve_client(int cfd) {
  static uint8_t buf[CBUF];
  uint8_t hdr[sizeof(tg_req_t)];
  size_t have = 0;          // header bytes in hand
  uint64_t pay_left = 0;    // payload bytes still to come for the current request
  int pay_big = 0;          // that payload is streamed, not staged
  for (;;) {
    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    for (uint8_t *p = buf, *end = buf + n; p < end;) {
      if (!pay_left) {
        size_t take = sizeof(hdr) - have < (size_t)(end - p) ? sizeof(hdr) - have : (size_t)(end - p);
        memcpy(hdr + have, p, take);
        have += take;
        p += take;
        if (have < sizeof(hdr)) break;
        have = 0;
        tg_req_t q;
        memcpy(&q, hdr, sizeof(q));
        note_request(&q);
        if (tg_req_answered(q.cmd)) fifo_push(&q);
        uint64_t pay = tg_req_payload(&q);
        pay_big = pay > STAGE - sizeof(hdr);
        if (pay_big) { stage_flush(); up_send(hdr, sizeof(hdr)); }
        else { if (g_stage_len + sizeof(hdr) + pay > STAGE) stage_flush(); stage_put(hdr, sizeof(hdr)); }
        pay_left = pay;
      } else {
        size_t take = pay_left < (uint64_t)(end - p) ? (size_t)pay_left : (size_t)(end - p);
        if (pay_big) up_send(p, take); else stage_put(p, take);
        pay_left -= take;
        p += take;
      }
    }
    stage_flush();
  }
  // The client is gone. Leave the upstream on a message boundary: a cut header was never sent and is dropped; a
  // cut payload has its header upstream already, and the server is waiting for the rest, so it gets zeros.
  if (have) say("client cut a request header after %zu of %zu bytes; dropped, nothing of it was forwarded", have, sizeof(hdr));
  if (pay_left) {
    say("client cut a write payload with %llu bytes to go; padding them with zeros to keep the upstream in step",
        (unsigned long long)pay_left);
    g_n_padded += pay_left;
    static const uint8_t zeros[64 << 10];
    while (pay_left) {
      size_t take = pay_left < sizeof(zeros) ? (size_t)pay_left : sizeof(zeros);
      up_send(zeros, take);
      pay_left -= take;
    }
  }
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
  uint8_t cmd = 0;
  uint64_t arg1 = 0, tail_left = 0;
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
        if (have_entry) { cmd = g_fifo[at % FIFO_CAP].cmd; arg1 = g_fifo[at % FIFO_CAP].arg1; }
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
        if (tg_resp_has_fd(cmd, &r)) {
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
        tail_left = tg_resp_tail(cmd, arg1, &r);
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
  fprintf(stderr, "usage: icudad --listen PATH --upstream PATH   (or ICUDAD_LISTEN / ICUDAD_UPSTREAM)\n");
  exit(2);
}

int main(int argc, char **argv) {
  const char *lpath = getenv("ICUDAD_LISTEN"), *upath = getenv("ICUDAD_UPSTREAM");
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--listen") && i + 1 < argc) lpath = argv[++i];
    else if (!strcmp(argv[i], "--upstream") && i + 1 < argc) upath = argv[++i];
    else usage();
  }
  if (!lpath || !*lpath || !upath || !*upath) usage();
  // checked here, before anything touches either path; tg_connect and tg_listen check again
  if (tg_is_real_socket(upath) || tg_is_real_socket(lpath)) {
    say("refusing: %s is the real TinyGPU server's socket; iCuda phase 0 never touches it",
        tg_is_real_socket(upath) ? upath : lpath);
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  if ((g_up = tg_connect(upath)) < 0) return 1;
  if ((g_lis = tg_listen(lpath, 16)) < 0) return 1;
  g_listen_path = lpath;
  signal(SIGTERM, on_term);
  signal(SIGINT, on_term);
  say("listening on %s, upstream %s", lpath, upath);

  pthread_t th;
  if (pthread_create(&th, NULL, upstream_main, NULL)) { say("pthread_create failed"); return 1; }

  for (;;) {
    int cfd = accept(g_lis, NULL, NULL);
    if (cfd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; say("accept: %s", strerror(errno)); return 1; }
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    tg_sockbuf(cfd);
    pthread_mutex_lock(&g_mu);
    g_session++;
    g_client = cfd;
    g_client_alive = 1;
    g_n_req = g_n_posted = g_n_cmdreg = g_n_map = g_n_mapfd = g_n_dropped = g_n_padded = 0;
    pthread_mutex_unlock(&g_mu);
    say("client %u connected", g_session);

    serve_client(cfd);

    // replies still owed to this client are read and dropped before anyone else gets a byte
    pthread_mutex_lock(&g_mu);
    g_client_alive = 0;
    unsigned long owed = (unsigned long)(g_fifo_tail - g_fifo_head);
    while (g_fifo_head != g_fifo_tail) pthread_cond_wait(&g_cv, &g_mu);
    g_client = -1;
    pthread_mutex_unlock(&g_mu);
    close(cfd);
    say("client %u gone: %lu requests (%lu posted), %lu PCI_COMMAND writes, %lu MAP_SYSMEM_FD, %lu MAP_SYSMEM, "
        "%lu replies owed at the end, %lu reply bytes dropped, %lu payload bytes padded",
        g_session, g_n_req, g_n_posted, g_n_cmdreg, g_n_mapfd, g_n_map, owed, g_n_dropped, g_n_padded);
  }
}
