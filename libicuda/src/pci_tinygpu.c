


// The TinyGPU backend, rewritten on common/tg_conn (the one validated implementation of the wire, shared with
// icudad). From macuda 523fe40 cuda-shim/libtinynv/src/pci_tinygpu.c, whose policies are kept as they were:
#include "internal.h"
#include "../../common/tg_conn.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DMA_SEGS_MAX 32

typedef struct {
  icd_dev_t dev;
  int fd, slot;
  uint32_t ndma;
  struct { void *va; size_t size; } dma[TG_MAX_SYSMEM];
  icd_lock_t lock;
  tg_conn_t conn;
} tgb_t;

static uint64_t deadline(tgb_t *t, uint64_t bytes) {
  return tg_deadline_ms((uint64_t)t->dev.timeout_ms + (bytes >> 20) * ICD_TIMEOUT_MS_PER_MB);
}


static int rc_of(tgb_t *t, int rc, const char *what) {
  if (rc == 0) return ICD_OK;
  if (rc == 1) return icd_fail(ICD_REFUSED, "tinygpu: %s: the server answered status 1", what);
  char why[256];
  switch (rc) {
  case TG_E_DEAD: {
    int s = tg_conn_state(&t->conn, why, sizeof(why));
    icd_latch(&t->dev, ICD_ST_LOST, "tinygpu: %s: the connection is %s: %s", what, tg_conn_state_name(s), why);
    return ICD_ELOST;
  }
  case TG_E_BUSY:

    icd_latch(&t->dev, ICD_ST_MISUSE, "tinygpu: %s: the engine found another caller inside the transport", what);
    return ICD_EBUSY;
  case TG_E_FULL: return icd_fail(ICD_EFULL, "tinygpu: %s: too many replies owed or split reads untaken", what);
  default:
    icd_latch(&t->dev, ICD_ST_MISUSE, "tinygpu: %s: refused by the engine (a stale token, or the fd lost O_NONBLOCK)", what);
    return ICD_EINVAL;
  }
}


#define OWN_OR_EFORK(t) do { if (getpid() != (t)->dev.owner) return icd_fail(ICD_EFORK, "tinygpu: this process (pid %d) did not open the session", (int)getpid()); } while (0)

static int call(tgb_t *t, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, tg_resp_t *r, int *fd_out, const char *what) {
  OWN_OR_EFORK(t);
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = bar, .arg0 = a0, .arg1 = a1, .arg2 = a2};
  char msg[256];
  size_t ml = 0;
  int rc = tg_call(&t->conn, &q, r, msg, sizeof(msg) - 1, &ml, fd_out, deadline(t, 0));
  if (rc == 1 && ml) {
    msg[ml] = 0;
    for (size_t i = 0; i < ml; i++) if (msg[i] < 0x20 || msg[i] > 0x7e) msg[i] = '?';
    return icd_fail(ICD_REFUSED, "tinygpu: %s: the server said no: %s", what, msg);
  }
  return rc_of(t, rc, what);
}

static int u_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  tg_resp_t r;
  int rc = call(d->ctx, CMD_CFG_READ, 0, off, size, 0, &r, NULL, "config read");
  if (rc == ICD_OK) *v = (uint32_t)r.resp0;
  return rc;
}
static int u_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  tg_resp_t r;
  return call(d->ctx, CMD_CFG_WRITE, 0, off, size, v, &r, NULL, "config write");
}
static int u_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  tg_resp_t r;
  int rc = call(d->ctx, CMD_MAP_BAR, (uint32_t)bar, 0, 0, 0, &r, NULL, "bar query");
  if (rc == ICD_OK) { *base = r.resp0; *size = r.resp1; }
  return rc;
}

static int u_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  tgb_t *t = b->dev->ctx;
  OWN_OR_EFORK(t);
  return rc_of(t, tg_mmio_read(&t->conn, (uint32_t)b->index, b->base + off, dst, n, deadline(t, n)), "MMIO read");
}
static int u_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  tgb_t *t = b->dev->ctx;
  OWN_OR_EFORK(t);
  return rc_of(t, tg_mmio_write(&t->conn, (uint32_t)b->index, b->base + off, src, n, NULL, deadline(t, n)), "MMIO write");
}
static int u_issue(const icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *tok) {
  tgb_t *t = b->dev->ctx;
  OWN_OR_EFORK(t);
  tg_tok_t k = {0};
  int rc = rc_of(t, tg_read_issue(&t->conn, (uint32_t)b->index, b->base + off, len, &k, deadline(t, 0)), "split read");
  tok->seq = k.seq;
  return rc;
}
static int u_take(const icd_bar_t *b, icd_tok_t *tok, void *dst, uint32_t len) {
  tgb_t *t = b->dev->ctx;
  OWN_OR_EFORK(t);
  return rc_of(t, tg_read_take(&t->conn, (tg_tok_t){.seq = tok->seq}, dst, len, deadline(t, 0)), "split read take");
}


#define LOCKED(t, what, body) do { int lk_ = icd_lock(&(t)->lock, &(t)->dev); if (lk_ < 0) return icd_forked(&(t)->dev, "tinygpu: " what); \
                                   if (!lk_) return icd_reentered(&(t)->dev, "tinygpu: " what); \
                                   int rc_ = (body); icd_unlock(&(t)->lock); return rc_; } while (0)
static int tgb_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) { tgb_t *t = b->dev->ctx; LOCKED(t, "MMIO read", u_rd(b, off, dst, n)); }
static int tgb_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) { tgb_t *t = b->dev->ctx; LOCKED(t, "MMIO write", u_wr(b, off, src, n)); }
static int tgb_issue(const icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *tok) { tgb_t *t = b->dev->ctx; LOCKED(t, "split read", u_issue(b, off, len, tok)); }
static int tgb_take(const icd_bar_t *b, icd_tok_t *tok, void *dst, uint32_t len) { tgb_t *t = b->dev->ctx; LOCKED(t, "split read take", u_take(b, tok, dst, len)); }
static const struct icd_bar_ops tgb_bar_ops = {tgb_rd, tgb_wr, tgb_issue, tgb_take};

static int tgb_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  (void)d; (void)bar; (void)off; (void)size;
  out->ptr = NULL;
  out->flags = ICD_WIN_DEVICE;
  out->ops = &tgb_bar_ops;
  return ICD_OK;
}


static int u_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  tgb_t *t = d->ctx;
  OWN_OR_EFORK(t);
  if (t->ndma >= TG_MAX_SYSMEM) return icd_fail(ICD_EFULL, "tinygpu: the server allows %d DMA buffers per session", TG_MAX_SYSMEM);
  tg_resp_t r;
  int fd = -1;
  tg_req_t q = {.cmd = CMD_MAP_SYSMEM_FD, .arg0 = size};
  int rc = rc_of(t, tg_call(&t->conn, &q, &r, NULL, 0, NULL, &fd, deadline(t, size)), "DMA allocation");
  if (rc != ICD_OK) { if (fd >= 0) close(fd); return rc; }
  t->ndma++;
  size_t mapped = (size_t)r.resp0;
  struct stat st;
  if (fstat(fd, &st) || st.st_size < 0 || (uint64_t)st.st_size < r.resp0) {
    close(fd);
    icd_latch(d, ICD_ST_LOST, "tinygpu: a DMA descriptor holds %lld bytes, the reply said %zu", (long long)st.st_size, mapped);
    return ICD_ELOST;
  }
  void *va = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (va == MAP_FAILED) return icd_fail(ICD_EFULL, "tinygpu: mmap of %zu DMA bytes failed: %s", mapped, strerror(errno));
  size_t npages = mapped / 0x1000;
  uint64_t *pages = npages ? calloc(npages, sizeof(uint64_t)) : NULL;
  if (!pages) { munmap(va, mapped); return icd_fail(ICD_EFULL, "tinygpu: no memory for a %zu-page list", npages); }

  const uint64_t *seg = va;
  size_t n = 0, nseg = 0, room = mapped / 16;
  const char *bad = NULL;
  for (; nseg < DMA_SEGS_MAX && nseg < room && n < npages; nseg++) {
    uint64_t a = seg[2 * nseg], l = seg[2 * nseg + 1];
    if (!l) break;
    if (a & 0xfff) { bad = "a segment that does not start on a page"; break; }
    if (l > UINT64_MAX - a - 0xfff) { bad = "a segment whose end wraps"; break; }
    for (uint64_t o = 0; o < l && n < npages; o += 0x1000) pages[n++] = a + o;
  }
  if (bad || n < npages) {
    free(pages);
    munmap(va, mapped);
    return icd_fail(ICD_REFUSED, "tinygpu: the DMA mapping describes %zu of %zu pages%s%s (the dext truncates past 32 segments)", n,
                    npages, bad ? ": " : "", bad ? bad : "");
  }
  t->dma[t->ndma - 1].va = va;
  t->dma[t->ndma - 1].size = mapped;

  if (mapped >= (1u << 20))
    icd_say("tinygpu: dma mapping %u: %zu bytes, iova %#llx..%#llx in %zu segment(s)", t->ndma - 1, mapped,
            (unsigned long long)pages[0], (unsigned long long)(pages[npages - 1] + 0xfff), nseg);
  *out = (icd_dma_t){.va = va, .size = mapped, .pages = pages, .npages = npages, .ctx = t};
  out->view = (icd_bar_t){.ptr = va, .base = 0, .size = mapped, .index = -1, .flags = ICD_WIN_HOST, .dev = d, .ops = NULL};
  return ICD_OK;
}
static void tgb_dma_free(icd_dev_t *d, icd_dma_t *dma) {
  (void)d;
  free(dma->pages);
  dma->pages = NULL;
  dma->npages = 0;
}

static int u_fence(icd_dev_t *d) {


  uint32_t v;
  return u_cfg_rd(d, 0, 2, &v);
}
static int tgb_quiesce(icd_dev_t *d) { return icd_quiesce_cfg(d); }
static int u_reset(icd_dev_t *d) {
  tg_resp_t r;
  return call(d->ctx, CMD_RESET, 0, 0, 0, 0, &r, NULL, "reset");
}
static int tgb_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) { tgb_t *t = d->ctx; LOCKED(t, "config read", u_cfg_rd(d, off, size, v)); }
static int tgb_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) { tgb_t *t = d->ctx; LOCKED(t, "config write", u_cfg_wr(d, off, size, v)); }
static int tgb_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) { tgb_t *t = d->ctx; LOCKED(t, "bar query", u_bar_info(d, bar, base, size)); }
static int tgb_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) { tgb_t *t = d->ctx; LOCKED(t, "DMA allocation", u_dma_alloc(d, size, out)); }
static int tgb_fence(icd_dev_t *d) { tgb_t *t = d->ctx; LOCKED(t, "fence", u_fence(d)); }
static int tgb_reset(icd_dev_t *d) { tgb_t *t = d->ctx; LOCKED(t, "reset", u_reset(d)); }
static void tgb_on_lost(icd_dev_t *d) {
  tgb_t *t = d->ctx;
  shutdown(t->fd, SHUT_RDWR);
}
static void tgb_close(icd_dev_t *d) {
  tgb_t *t = d->ctx;
  for (uint32_t i = 0; i < t->ndma; i++) if (t->dma[i].va) munmap(t->dma[i].va, t->dma[i].size);

  if (!icd_foreign(d)) {
    icd_session_fd_del(t->slot);
    close(t->fd);
    icd_lock_fini(&t->lock);
  }
  free(t);
}
static const struct icd_dev_ops tgb_ops = {tgb_cfg_rd, tgb_cfg_wr, tgb_bar_info, tgb_bar_open, tgb_dma_alloc, tgb_dma_free,
                                           tgb_fence, tgb_quiesce, tgb_reset, tgb_close, tgb_on_lost, NULL};


static int fd_high(int fd) {
  if (fd < 0 || fd > 2) return fd;
  int hi = fcntl(fd, F_DUPFD_CLOEXEC, 3), e = errno;
  close(fd);
  errno = e;
  return hi;
}

static int connect_guarded(const char *path, uint32_t timeout_ms) {
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(a.sun_path)) return icd_fail(-1, "tinygpu: socket path is too long: %s", path);


  if (tg_is_real_socket(path)) return icd_fail(-1, "tinygpu: refusing %s: that is the real TinyGPU server's socket; libicuda talks to icudad", path);
  memcpy(a.sun_path, path, strlen(path) + 1);
  int low = socket(AF_UNIX, SOCK_STREAM, 0);
  if (low < 0) return icd_fail(-1, "tinygpu: socket: %s", strerror(errno));
  int fd = fd_high(low);
  if (fd < 0) return icd_fail(-1, "tinygpu: socket() gave fd %d and no descriptor above 2 is free (%s); a session on 0-2 would "
                              "take this process's stdio as requests, so none is opened", low, strerror(errno));
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  tg_sockbuf(fd);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  uint64_t dl = tg_deadline_ms(timeout_ms);
  for (;;) {
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 || errno == EISCONN) return fd;
    int e = errno;
    if (e == EINTR) continue;
    if (e == EINPROGRESS || e == EALREADY) {
      struct pollfd p = {.fd = fd, .events = POLLOUT, .revents = 0};
      uint64_t now = tg_now_ns();
      int ms = now >= dl ? 0 : (int)((dl - now) / 1000000u) + 1;
      if (poll(&p, 1, ms) == 1) {
        int err = 0;
        socklen_t l = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) == 0 && err == 0) return fd;
        e = err ? err : e;
      } else e = ETIMEDOUT;
    } else if (e == EAGAIN && tg_now_ns() < dl) {
      struct timespec ns = {0, 5 * 1000 * 1000};
      nanosleep(&ns, NULL);
      continue;
    }
    close(fd);
    return icd_fail(-1, "tinygpu: no server on %s: %s", path, strerror(e));
  }
}

static int open_connected(tgb_t *t, int fd, icd_dev_t **out) {
  t->slot = icd_session_fd_add(fd);
  if (t->slot < 0) {
    close(fd);
    icd_dev_discard(&t->dev);
    free(t);
    return icd_fail(ICD_EFULL, "tinygpu: too many sessions in this process");
  }
  t->fd = fd;
  tg_conn_init(&t->conn, fd);
  tg_conn_set_stop(&t->conn, &icd_crashed);
  icd_lock_init(&t->lock);
  *out = &t->dev;
  return ICD_OK;
}

int icd_open_tinygpu_socketpair(int fd, icd_dev_t **out) {
  if (!out) return ICD_EINVAL;
  *out = NULL;
  struct sockaddr_un local = {0}, peer = {0};
  socklen_t ll = sizeof(local), pl = sizeof(peer), tl = sizeof(int);
  int type = 0;
  if (getsockname(fd, (struct sockaddr *)&local, &ll) || getpeername(fd, (struct sockaddr *)&peer, &pl) ||
      getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) || local.sun_family != AF_UNIX || peer.sun_family != AF_UNIX ||
      local.sun_path[0] || peer.sun_path[0] || type != SOCK_STREAM)
    return icd_fail(ICD_EINVAL, "tinygpu: private channel must be an unnamed connected Unix stream socketpair");
  int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  if (copy < 0) return icd_fail(ICD_EINVAL, "tinygpu: cannot duplicate private channel: %s", strerror(errno));
  int one = 1;
  setsockopt(copy, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  tg_sockbuf(copy);
  if (fcntl(copy, F_SETFL, fcntl(copy, F_GETFL) | O_NONBLOCK) < 0) {
    close(copy);
    return icd_fail(ICD_EINVAL, "tinygpu: cannot make private channel nonblocking: %s", strerror(errno));
  }
  tgb_t *t = calloc(1, sizeof(*t));
  if (!t) { close(copy); return icd_fail(ICD_EFULL, "tinygpu: out of memory"); }
  icd_dev_init(&t->dev, &tgb_ops, t, "tinygpu", ICD_CAP_LIVE);
  return open_connected(t, copy, out);
}

int icd_open_tinygpu(const char *path, icd_dev_t **out) {
  if (!out) return ICD_EINVAL;
  *out = NULL;
  if (!path) {
    path = getenv("TINYNV_SOCKET");
    if (path && !*path) path = NULL;
    if (!path) return icd_fail(ICD_EINVAL, "tinygpu: no socket named (TINYNV_SOCKET is unset or empty)");
  }
  tgb_t *t = calloc(1, sizeof(*t));
  if (!t) return icd_fail(ICD_EFULL, "tinygpu: out of memory");
  icd_dev_init(&t->dev, &tgb_ops, t, "tinygpu", ICD_CAP_LIVE);
  int fd = connect_guarded(path, t->dev.timeout_ms);
  if (fd < 0) { icd_dev_discard(&t->dev); free(t); return ICD_EINVAL; }
  return open_connected(t, fd, out);
}
