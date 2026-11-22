// The backend-neutral half of the transport: the gate and checks in front of every op, the sticky latch, bounded
// logging, the fork rules and the atexit teardown. See include/icuda_pci.h for the contract.
#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "the crash flag and the latch must be lock-free (async-signal-safe)");
_Atomic unsigned icd_proc_gen;
_Atomic unsigned long icd_session_serial = 1;
// The sessions this process opened and has not closed, as one word updated whole: their count in the top 16 bits, the
// XOR of their serials (48 bits) below - with one open, the XOR is its serial. One word, so a reader never sees a count
// from one moment and a serial from another; a plain atomic store, so the fork child can clear it.
static _Atomic uint64_t g_live;
#define LIVE_SERIAL_MASK ((1ull << 48) - 1)
static void live_update(unsigned long serial, int delta) {
  uint64_t v = atomic_load(&g_live), n;
  do {
    uint64_t cnt = v >> 48;
    cnt = delta > 0 ? cnt + 1 : cnt ? cnt - 1 : 0;
    n = (cnt << 48) | ((v ^ (uint64_t)serial) & LIVE_SERIAL_MASK);
  } while (!atomic_compare_exchange_weak(&g_live, &v, n));
}
unsigned long icd_sole_session(void) {
  uint64_t v = atomic_load(&g_live);
  return (v >> 48) == 1 ? (unsigned long)(v & LIVE_SERIAL_MASK) : 0;
}

static _Thread_local char t_err[256];
const char *icd_last_error(void) { return t_err; }
int icd_fail(int rc, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(t_err, sizeof(t_err), fmt, ap);
  va_end(ap);
  return rc;
}

// ---- stderr, bounded and without SIGPIPE (audit M2) ----
static void write_stderr(const char *p, size_t n) {
  sigset_t pipe_set, old, pend;
  sigemptyset(&pipe_set);
  sigaddset(&pipe_set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
  int was_pending = sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE);
  struct pollfd pf = {.fd = 2, .events = POLLOUT, .revents = 0};
  int r, tries = 0;
  do r = poll(&pf, 1, 100); while (r < 0 && errno == EINTR && ++tries < 3);
  if (r == 1 && (pf.revents & POLLOUT) && !(pf.revents & (POLLNVAL | POLLERR))) {
    ssize_t k;
    do k = write(2, p, n); while (k < 0 && errno == EINTR);
    if (k < 0 && errno == EPIPE && !was_pending && sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE)) {
      int s;
      sigwait(&pipe_set, &s);   // the SIGPIPE this write raised, consumed while it is still blocked
    }
  }
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}
void icd_say(const char *fmt, ...) {
  char b[640];
  int k = snprintf(b, sizeof(b), "libicuda: ");
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(b + k, sizeof(b) - (size_t)k - 1, fmt, ap);
  va_end(ap);
  size_t n = (size_t)k + (m < 0 ? 0 : (size_t)m < sizeof(b) - (size_t)k - 1 ? (size_t)m : sizeof(b) - (size_t)k - 2);
  b[n++] = '\n';
  write_stderr(b, n);
}
// A regular-file stderr is pushed to disk after a latch line, as macuda did (a panic once took the log's unsynced
// tail). Only after the disconnect: the owner's clear does not wait on a drive cache flush (audit M1).
static void sync_stderr(void) {
  struct stat st;
  if (fstat(2, &st) || !S_ISREG(st.st_mode)) return;
#ifdef F_FULLFSYNC
  if (fcntl(2, F_FULLFSYNC) != -1) return;
#endif
  fsync(2);
}

// ---- the fork rules ----
#define ICD_MAX_SESSIONS 16
static _Atomic int g_sess[ICD_MAX_SESSIONS];   // fd + 1; 0 is a free slot
int icd_session_fd_add(int fd) {
  for (int i = 0; i < ICD_MAX_SESSIONS; i++) {
    int e = 0;
    if (atomic_compare_exchange_strong(&g_sess[i], &e, fd + 1)) return i;
  }
  return -1;
}
void icd_session_fd_del(int slot) { if (slot >= 0 && slot < ICD_MAX_SESSIONS) atomic_store(&g_sess[slot], 0); }
// In the child, before fork returns there: async-signal-safe calls only (the child of a multithreaded process).
// Mark every session foreign, close the child's copies of their descriptors (an inherited copy in a long-lived child
// would keep the session open after the opener dies, and its owner would never see it end), and put back the signal
// dispositions the crash path replaced. A close of a copy does not end the session: the opener still holds it.
static void atfork_child(void) {
  atomic_fetch_add(&icd_proc_gen, 1);
  atomic_store(&g_live, 0);   // every session here is the opener's
  for (int i = 0; i < ICD_MAX_SESSIONS; i++) {
    int v = atomic_exchange(&g_sess[i], 0);
    if (v > 0) close(v - 1);
  }
  icd_crash_atfork_child();
}
static pthread_once_t g_fork_once = PTHREAD_ONCE_INIT;
static void fork_register(void) { pthread_atfork(NULL, NULL, atfork_child); }

int icd_foreign(icd_dev_t *d) {
  return atomic_load(&icd_proc_gen) != d->gen || getpid() != d->owner;
}

static uint32_t env_timeout(void) {
  const char *e = getenv("ICUDA_TIMEOUT_MS");
  if (!e || !*e) return ICD_TIMEOUT_DEFAULT_MS;
  char *end;
  errno = 0;
  unsigned long v = strtoul(e, &end, 10);
  if (errno || *end || e[0] == '-' || v < 1 || v > 600000) {
    icd_say("ICUDA_TIMEOUT_MS=%s is not a number of milliseconds from 1 to 600000; using %u", e, ICD_TIMEOUT_DEFAULT_MS);
    return ICD_TIMEOUT_DEFAULT_MS;
  }
  return (uint32_t)v;
}

void icd_dev_init(icd_dev_t *d, const struct icd_dev_ops *ops, void *ctx, const char *name, unsigned caps) {
  pthread_once(&g_fork_once, fork_register);
  memset(d, 0, sizeof(*d));
  d->ops = ops;
  d->ctx = ctx;
  d->name = name;
  d->caps = caps;
  d->timeout_ms = env_timeout();
  d->gen = atomic_load(&icd_proc_gen);
  d->owner = getpid();
  d->serial = (unsigned long)((atomic_fetch_add(&icd_session_serial, 1) + 1) & LIVE_SERIAL_MASK);
  if (!d->serial) d->serial = 1;
  live_update(d->serial, +1);
  atomic_init(&d->state, ICD_ST_OK);
  atomic_init(&d->claimed, 0);
}

void icd_dev_discard(icd_dev_t *d) {
  if (d && !icd_foreign(d)) live_update(d->serial, -1);
}

void icd_set_timeout(icd_dev_t *d, uint32_t ms) {
  if (d) d->timeout_ms = ms < 1 ? 1 : ms > 600000 ? 600000 : ms;
}

// ---- the session lock ----
void icd_lock_init(icd_lock_t *l) {
  pthread_mutex_init(&l->mu, NULL);
  atomic_init(&l->holder, 0);
}
void icd_lock_fini(icd_lock_t *l) { pthread_mutex_destroy(&l->mu); }
int icd_lock(icd_lock_t *l, icd_dev_t *d) {
  if (icd_foreign(d)) return -1;   // before the lock, always: a forked child never waits on its copy
  uintptr_t me = (uintptr_t)pthread_self();
  if (atomic_load_explicit(&l->holder, memory_order_relaxed) == me) return 0;   // only this thread stores its own id
  pthread_mutex_lock(&l->mu);
  atomic_store_explicit(&l->holder, me, memory_order_relaxed);
  return 1;
}
void icd_unlock(icd_lock_t *l) {
  atomic_store_explicit(&l->holder, 0, memory_order_relaxed);
  pthread_mutex_unlock(&l->mu);
}
int icd_forked(icd_dev_t *d, const char *what) {
  return icd_fail(ICD_EFORK, "%s: this process (pid %d) did not open the %s session", what, (int)getpid(), d->name);
}
int icd_reentered(icd_dev_t *d, const char *what) {
  icd_latch(d, ICD_ST_MISUSE, "%s: called from a signal handler that interrupted this thread inside the transport", what);
  return ICD_EBUSY;
}

// ---- the latch ----
int icd_latch(icd_dev_t *d, int st, const char *fmt, ...) {
  int exp = 0;
  if (!atomic_compare_exchange_strong(&d->claimed, &exp, 1)) return 0;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(d->why, sizeof(d->why), fmt, ap);
  va_end(ap);
  atomic_store_explicit(&d->state, st, memory_order_release);
  icd_fail(0, "%s", d->why);
  // the disconnect first (design.zh-TW.md, decided 2): never in a forked child (its copy is closed, and a shutdown
  // would end the opener's session), never after the crash handler
  if (d->ops->on_lost && !icd_foreign(d) && !atomic_load(&icd_crashed)) d->ops->on_lost(d);
  icd_say("%s session %s: %s. Every later call fails at once without touching it%s", d->name,
          st == ICD_ST_MISUSE ? "stopped on a driver bug" : "LOST", d->why,
          d->ops->on_lost ? "; the session is closed, so its owner (icudad) clears bus mastering" : "");
  sync_stderr();
  return 1;
}

int icd_state(icd_dev_t *d, char *why, size_t n) {
  int s;
  const char *w = "";
  if (!d) { s = ICD_ST_MISUSE; w = "no device"; }
  else if (icd_foreign(d)) { s = ICD_ST_FOREIGN; w = "this process is a forked child of the session's opener"; }
  else if (atomic_load(&icd_crashed)) { s = ICD_ST_CRASHED; w = "the crash handler ran"; }
  else if ((s = atomic_load_explicit(&d->state, memory_order_acquire)) != ICD_ST_OK) w = d->why;
  if (why && n) snprintf(why, n, "%s", w);
  return s;
}

static int dev_misuse(icd_dev_t *d, const char *what, uint64_t a, uint64_t b) {
  icd_latch(d, ICD_ST_MISUSE, "%s refused here (%#llx, %#llx): a driver bug, nothing was sent", what, (unsigned long long)a,
            (unsigned long long)b);
  return ICD_EINVAL;
}
int icd_misuse(icd_bar_t *b, const char *what, uint64_t off, uint64_t n) {
  if (!b->dev) return icd_fail(ICD_EINVAL, "a %s on a window that is not open", what);
  icd_latch(b->dev, ICD_ST_MISUSE, "a %s of %llu bytes at %#llx is outside, or misaligned in, bar %d's window [%#llx, +%#llx): "
            "a driver bug, nothing was sent", what, (unsigned long long)n, (unsigned long long)off, b->index,
            (unsigned long long)b->base, (unsigned long long)b->size);
  return ICD_EINVAL;
}

// ---- device ops ----
static int cfg_args(uint32_t off, uint32_t size) {
  return (size == 1 || size == 2 || size == 4) && off < ICD_CFG_SIZE && size <= ICD_CFG_SIZE - off && off % size == 0;
}
int icd_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  if (!v) return ICD_EINVAL;
  *v = 0xffffffffu;
  int rc = icd_gate(d);
  if (rc) return rc;
  if (!cfg_args(off, size)) return dev_misuse(d, "a config read", off, size);
  rc = d->ops->cfg_rd(d, off, size, v);
  if (rc != ICD_OK) *v = 0xffffffffu;
  return rc;
}
int icd_cfg_rd_timed(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  if (!v) return ICD_EINVAL;
  *v = 0xffffffffu;
  int rc = icd_gate(d);
  if (rc) return rc;
  if (!cfg_args(off, size)) return dev_misuse(d, "a config read", off, size);
  rc = (d->ops->cfg_rd_timed ? d->ops->cfg_rd_timed : d->ops->cfg_rd)(d, off, size, v);
  if (rc != ICD_OK) *v = 0xffffffffu;
  return rc;
}
int icd_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  int rc = icd_gate(d);
  if (rc) return rc;
  if (!cfg_args(off, size) || (size < 4 && (v >> (8 * size)))) return dev_misuse(d, "a config write", off, v);
  return d->ops->cfg_wr(d, off, size, v);
}
int icd_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  int rc = icd_gate(d);
  if (rc) return rc;
  if (bar < 0 || bar >= ICD_MAX_BARS) return icd_fail(ICD_EINVAL, "bar %d is out of range", bar);
  uint64_t b = 0, s = 0;
  rc = d->ops->bar_info(d, bar, &b, &s);
  if (rc == ICD_OK) { if (base) *base = b; if (size) *size = s; }
  return rc;
}
int icd_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  if (!out) return ICD_EINVAL;
  memset(out, 0, sizeof(*out));
  uint64_t bs = 0;
  int rc = icd_bar_info(d, bar, NULL, &bs);
  if (rc) return rc;
  if (off > bs) return icd_fail(ICD_EINVAL, "a window at %#llx is past bar %d's %#llx bytes", (unsigned long long)off, bar, (unsigned long long)bs);
  if (!size) size = bs - off;
  if (size > bs - off)
    return icd_fail(ICD_EINVAL, "window [%#llx, +%#llx) is outside bar %d of %#llx bytes", (unsigned long long)off,
                    (unsigned long long)size, bar, (unsigned long long)bs);
  if (off & 3) return icd_fail(ICD_EINVAL, "a device window must start on a word (%#llx)", (unsigned long long)off);
  rc = d->ops->bar_open(d, bar, off, size, out);
  if (rc) { memset(out, 0, sizeof(*out)); return rc; }
  out->base = off;
  out->size = size;
  out->index = bar;
  out->dev = d;
  return ICD_OK;
}
int icd_bar_sub(const icd_bar_t *b, uint64_t off, uint64_t size, icd_bar_t *out) {
  if (!b || !out || !b->dev) return icd_fail(ICD_EINVAL, "a sub-window of a window that is not open");
  if (off > b->size) return icd_fail(ICD_EINVAL, "a sub-window at %#llx is past its window's %#llx bytes", (unsigned long long)off, (unsigned long long)b->size);
  if (!size) size = b->size - off;
  if (size > b->size - off || !icd_win_aligned(b, off))
    return icd_fail(ICD_EINVAL, "sub-window [%#llx, +%#llx) does not fit, or is misaligned in, its window of %#llx bytes",
                    (unsigned long long)off, (unsigned long long)size, (unsigned long long)b->size);
  icd_bar_t s = *b;
  s.base += off;
  if (s.ptr) s.ptr += off;
  s.size = size;
  *out = s;
  return ICD_OK;
}
int icd_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  if (!out) return ICD_EINVAL;
  memset(out, 0, sizeof(*out));
  int rc = icd_gate(d);
  if (rc) return rc;
  if (!size || size > ICD_DMA_MAX) return icd_fail(ICD_EINVAL, "a DMA buffer of %zu bytes (1 to %llu)", size, (unsigned long long)ICD_DMA_MAX);
  rc = d->ops->dma_alloc(d, size, out);
  if (rc) { memset(out, 0, sizeof(*out)); return rc; }
  out->view.dev = d;
  return ICD_OK;
}
void icd_dma_free(icd_dev_t *d, icd_dma_t *dma) {
  if (!d || !dma) return;
  d->ops->dma_free(d, dma);
  memset(dma, 0, sizeof(*dma));
}
int icd_fence(icd_dev_t *d) {
  int rc = icd_gate(d);
  return rc ? rc : d->ops->fence(d);
}
int icd_quiesce(icd_dev_t *d) {
  if (icd_gate(d)) return ICD_BM_UNKNOWN;
  if (d->caps & ICD_CAP_NO_DEVICE) return ICD_BM_OFF;
  return d->ops->quiesce(d) == ICD_BM_OFF ? ICD_BM_OFF : ICD_BM_UNKNOWN;
}
int icd_quiesce_cfg(icd_dev_t *d) {
  uint32_t cmd, after;
  if (icd_cfg_rd(d, ICD_PCI_COMMAND, 2, &cmd) != ICD_OK) return ICD_BM_UNKNOWN;
  // all ones: no function answers there; writing cmd & ~MASTER would put 0xfffb into whatever answers next
  if (cmd == 0xffff) return ICD_BM_UNKNOWN;
  if ((cmd & ICD_PCI_COMMAND_MASTER) && icd_cfg_wr(d, ICD_PCI_COMMAND, 2, (cmd & ~(uint32_t)ICD_PCI_COMMAND_MASTER) & 0xffff) != ICD_OK)
    return ICD_BM_UNKNOWN;
  // read back: the write has landed, and the card says what it now is
  if (icd_cfg_rd(d, ICD_PCI_COMMAND, 2, &after) != ICD_OK || after == 0xffff || (after & ICD_PCI_COMMAND_MASTER)) return ICD_BM_UNKNOWN;
  return ICD_BM_OFF;
}
int icd_reset(icd_dev_t *d) {
  int rc = icd_gate(d);
  return rc ? rc : d->ops->reset(d);
}

// ---- the split read ----
enum { TOK_NONE = 0, TOK_PENDING = 1, TOK_HAVE = 2 };
int icd_rd_issue(icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *t) {
  if (!t) return ICD_EINVAL;
  memset(t, 0, sizeof(*t));
  if (!b) return ICD_EINVAL;
  int bad_len = len < 1 || len > 8 || ((b->flags & ICD_WIN_DEVICE) && len != 4 && len != 8);
  int rc = icd_win_check(b, "split read", off, bad_len ? 0 : len);
  if (rc) return rc;
  if (bad_len) return icd_misuse(b, "split read (1 to 8 bytes; 4 or 8 on device memory)", off, len);
  t->len = len;
  if (b->ptr || !b->ops->rd_issue) {   // mapped, or a backend without a split read: answered now, kept in the token
    rc = icd_rd(b, off, &t->val, len);
    if (rc == ICD_OK) t->state = TOK_HAVE;
    return rc;
  }
  rc = b->ops->rd_issue(b, off, len, t);
  if (rc == ICD_OK) t->state = TOK_PENDING;
  return rc;
}
int icd_rd_take(icd_bar_t *b, icd_tok_t *t, void *dst, uint32_t len) {
  if (!t || !dst || !b) return ICD_EINVAL;
  memset(dst, 0xff, len <= 8 ? len : 8);
  int rc = icd_gate(b->dev);
  if (rc) return rc;
  if (t->state == TOK_NONE || t->len != len) return icd_misuse(b, "take of a token never issued, taken already, or of another length", 0, len);
  if (t->state == TOK_HAVE) {
    memcpy(dst, &t->val, len);
    t->state = TOK_NONE;
    return ICD_OK;
  }
  t->state = TOK_NONE;
  rc = b->ops->rd_take(b, t, dst, len);
  if (rc != ICD_OK) memset(dst, 0xff, len);
  return rc;
}

// ---- closing and the end of the process ----
static icd_dev_t *g_td_dev;
static void (*g_td_fn)(void *);
static void *g_td_arg;
static void td_trampoline(void) {
  icd_dev_t *d = g_td_dev;
  void (*fn)(void *) = g_td_fn;
  // the opener only: not in a forked child, not after the crash handler (audit H5, C1)
  if (!d || !fn || icd_foreign(d) || atomic_load(&icd_crashed)) return;
  g_td_fn = NULL;
  sigset_t pipe_set;
  sigemptyset(&pipe_set);
  sigaddset(&pipe_set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &pipe_set, NULL);   // the teardown's logging must not kill it (audit M2)
  fn(g_td_arg);
}
int icd_atexit_teardown(icd_dev_t *d, void (*fn)(void *), void *arg) {
  static int registered;
  if (!d || !fn) return ICD_EINVAL;
  if (icd_foreign(d)) return ICD_EFORK;
  g_td_dev = d;
  g_td_arg = arg;
  g_td_fn = fn;
  if (!registered) {
    if (atexit(td_trampoline)) return icd_fail(ICD_EFULL, "atexit refused the teardown");
    registered = 1;
  }
  return ICD_OK;
}
void icd_close(icd_dev_t *d) {
  if (!d) return;
  if (g_td_dev == d) { g_td_fn = NULL; g_td_dev = NULL; }
  icd_dev_discard(d);   // a forked child's copy was never counted there
  d->ops->close(d);
}
