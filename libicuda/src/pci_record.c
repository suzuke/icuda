// The recorder: a session's ops written down as pci_replay.c reads them back (include/icuda_record.h has the contract,
// docs/boot-trace.zh-TW.md the card runbook). Written for iCuda; macuda recorded in python, inside tinygrad
// (cuda-shim/libtinynv/tools/nv_trace.py), and this keeps that recorder's line format and its rules:
//   - a read that repeats with the same bytes is one line with a count ("x<N>"); THE VALUE IS PART OF THE KEY, so a run
//     holds one value and the read that first sees a change always starts a new line (the replay forgives a poll
//     served fewer times than recorded on exactly that ground);
//   - a write carries its FNV-1a hash, and its bytes inline when it is at most 32 bytes long;
//   - host memory the device writes (GSP-RM's queues) is recorded as the driver reads it, through the DMA view, which
//     is the half a recorder on the socket (icudad, or macuda's nv_wire_proxy.py) never sees: those bytes reach this
//     process through a shared mapping, not through a message.
// It interposes on the open session (the device's ops are swapped, its context kept), so the session is the same one:
// one latch, one serial, one backend lock. The recorder's own lock is taken outside the backend's and held across the
// backend call and the line it writes, so the trace's order is the order the ops ran in.
#include "../include/icuda_record.h"
#include "../include/icuda_replay.h"
#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

#define REC_MAX_MEM 4096                 // DMA buffers in one recording (the server allows 128 per session)
#define REC_INLINE 32                    // writes at most this long are kept whole, as nv_trace.py does
#define REC_MAX_OPS (ICD_REPLAY_MAX_OPS - 64)

enum { K_CFGR, K_CFGW, K_BARI, K_MMIOR, K_MMIOW, K_MEMR, K_MEMW, K_DMA, K_RESET, K_N };
static const char *const kname[K_N] = {"cfgr", "cfgw", "bari", "mmior", "mmiow", "memr", "memw", "dma", "reset"};

typedef struct { const struct icd_bar_ops *ops; volatile uint8_t *ptr0; unsigned flags; int have; } tmpl_t;

static struct {
  icd_dev_t *dev;                        // the recorded session; NULL when none
  const struct icd_dev_ops *inner;       // its backend's ops
  icd_lock_t lock;
  int lock_ready, atexit_done;
  int active, finished;
  char why[256];
  FILE *trace, *blob;
  char tpart[1040], bpart[1040], tfin[1040], bfin[1040];
  uint64_t blob_off, bytes, max_bytes;
  size_t nops, counts[K_N];
  // the read being coalesced
  int pend, pk, pres;
  uint64_t poff, plen, pat, phash, pcount;
  tmpl_t bar[ICD_MAX_BARS];
  struct { icd_dma_t inner; int used; } mem[REC_MAX_MEM];
  int nmem;
} R;

static uint64_t fnv1a(const void *data, size_t n) {   // pci_replay.c's, and nv_trace.py's
  const uint8_t *p = data;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

// ---- stopping: the files go, the session goes on ----
static void stop(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void stop(const char *fmt, ...) {
  if (!R.active) return;
  R.active = 0;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(R.why, sizeof(R.why), fmt, ap);
  va_end(ap);
  if (R.trace) fclose(R.trace);
  if (R.blob) fclose(R.blob);
  R.trace = R.blob = NULL;
  unlink(R.tpart);
  unlink(R.bpart);
  icd_say("record: STOPPED, no trace is written (the .part files are removed): %s. The session goes on unrecorded", R.why);
}

static void line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void line(const char *fmt, ...) {
  if (!R.active) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vfprintf(R.trace, fmt, ap);
  va_end(ap);
  if (n < 0) { stop("writing %s failed: %s", R.tpart, strerror(errno)); return; }
  R.bytes += (uint64_t)n;
  if (R.bytes > R.max_bytes) stop("the trace and blob passed ICUDA_RECORD_MAX_MB (%llu MB)", (unsigned long long)(R.max_bytes >> 20));
}

static void flush_pending(void) {
  if (!R.pend) return;
  R.pend = 0;
  if (R.pcount > 1)
    line("%s %s:%d %#llx %llu %#llx %#llx x%llu\n", kname[R.pk], R.pk == K_MEMR ? "mem" : "bar", R.pres,
         (unsigned long long)R.poff, (unsigned long long)R.plen, (unsigned long long)R.pat, (unsigned long long)R.phash,
         (unsigned long long)R.pcount);
  else
    line("%s %s:%d %#llx %llu %#llx %#llx\n", kname[R.pk], R.pk == K_MEMR ? "mem" : "bar", R.pres, (unsigned long long)R.poff,
         (unsigned long long)R.plen, (unsigned long long)R.pat, (unsigned long long)R.phash);
}

// one more operation: the bound first, then whatever read was being coalesced
static int begin(int k) {
  if (!R.active) return 0;
  if (R.nops >= REC_MAX_OPS) { stop("more than %u operations, the replay's bound", (unsigned)REC_MAX_OPS); return 0; }
  R.nops++;
  R.counts[k]++;
  return 1;
}
static void op_line(int k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void op_line(int k, const char *fmt, ...) {
  if (!begin(k)) return;
  flush_pending();
  char b[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  line("%s\n", b);
}
static void failed(const char *what, int rc) {
  if (!R.active) return;
  flush_pending();
  line("# failed: %s returned %d (not an operation: the replay reads past this line)\n", what, rc);
}

static void rec_read(int k, int res, uint64_t off, const void *data, size_t n) {
  if (!R.active) return;
  uint64_t h = fnv1a(data, n);
  if (R.pend && R.pk == k && R.pres == res && R.poff == off && R.plen == n && R.phash == h && R.pcount < ICD_REPLAY_MAX_COUNT) {
    R.pcount++;
    R.counts[k]++;
    return;
  }
  if (!begin(k)) return;
  flush_pending();
  if (n && fwrite(data, 1, n, R.blob) != n) { stop("writing %s failed: %s", R.bpart, strerror(errno)); return; }
  R.bytes += n;
  if (R.bytes > R.max_bytes) { stop("the trace and blob passed ICUDA_RECORD_MAX_MB (%llu MB)", (unsigned long long)(R.max_bytes >> 20)); return; }
  R.pend = 1;
  R.pk = k;
  R.pres = res;
  R.poff = off;
  R.plen = n;
  R.pat = R.blob_off;
  R.phash = h;
  R.pcount = 1;
  R.blob_off += n;
}
static void rec_write(int k, int res, uint64_t off, const void *data, size_t n) {
  if (!begin(k)) return;
  flush_pending();
  line("%s %s:%d %#llx %zu %#llx", kname[k], k == K_MEMW ? "mem" : "bar", res, (unsigned long long)off, n,
       (unsigned long long)fnv1a(data, n));
  if (n <= REC_INLINE) {
    char hex[2 * REC_INLINE + 2];
    for (size_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", ((const uint8_t *)data)[i]);
    hex[2 * n] = 0;
    if (n) line(" %s", hex);
  }
  line("\n");
}

// ---- the lock: ops run in the order their lines are written ----
// 1 held; 0 not held, and the op is forwarded unrecorded (a forked child, or a signal handler re-entering on the
// thread inside an op: the backend refuses those itself, exactly as it would without the recorder)
static int take(icd_dev_t *d) { return icd_lock(&R.lock, d) == 1; }
static void give(void) { icd_unlock(&R.lock); }

// ---- device ops ----
static int r_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  if (!take(d)) return R.inner->cfg_rd(d, off, size, v);
  int rc = R.inner->cfg_rd(d, off, size, v);
  if (rc == ICD_OK) op_line(K_CFGR, "cfgr %#x %u %#x", off, size, *v);
  else failed("a config read", rc);
  give();
  return rc;
}
static int r_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  if (!take(d)) return R.inner->cfg_wr(d, off, size, v);
  int rc = R.inner->cfg_wr(d, off, size, v);
  if (rc == ICD_OK) op_line(K_CFGW, "cfgw %#x %u %#x", off, size, v);
  else failed("a config write", rc);
  give();
  return rc;
}
static int r_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  if (!take(d)) return R.inner->bar_info(d, bar, base, size);
  int rc = R.inner->bar_info(d, bar, base, size);
  if (rc == ICD_OK) op_line(K_BARI, "bari %d %#llx %#llx", bar, (unsigned long long)*base, (unsigned long long)*size);
  else failed("a bar query", rc);
  give();
  return rc;
}

// a window as the backend handed it out, at this window's place: what an access is forwarded through
static icd_bar_t inner_window(const icd_bar_t *b) {
  icd_bar_t w = *b;
  if (b->flags & ICD_WIN_HOST) {
    const icd_bar_t *v = &R.mem[b->index].inner.view;
    w.ptr = v->ptr ? v->ptr + b->base : NULL;
    w.ops = v->ops;
  } else {
    const tmpl_t *t = &R.bar[b->index];
    w.ptr = t->ptr0 ? t->ptr0 + b->base : NULL;
    w.ops = t->ops;
  }
  return w;
}
static int r_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  icd_bar_t w = inner_window(b);
  if (!take(b->dev)) return icd_rd(&w, off, dst, n);
  int rc = icd_rd(&w, off, dst, n);
  int host = (b->flags & ICD_WIN_HOST) != 0;
  if (rc == ICD_OK) rec_read(host ? K_MEMR : K_MMIOR, b->index, b->base + off, dst, n);
  else failed(host ? "a host memory read" : "a register read", rc);
  give();
  return rc;
}
static int r_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  icd_bar_t w = inner_window(b);
  if (!take(b->dev)) return icd_wr(&w, off, src, n);
  int rc = icd_wr(&w, off, src, n);
  int host = (b->flags & ICD_WIN_HOST) != 0;
  if (rc == ICD_OK) rec_write(host ? K_MEMW : K_MMIOW, b->index, b->base + off, src, n);
  else failed(host ? "a host memory write" : "a register write", rc);
  give();
  return rc;
}
// no split read: icd_rd_issue answers at the issue through r_rd, so the read is written where the replay serves it
static const struct icd_bar_ops r_bar_ops = {r_rd, r_wr, NULL, NULL};

static int r_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  int rc = R.inner->bar_open(d, bar, off, size, out);   // local: nothing is sent, nothing to record
  if (rc != ICD_OK) return rc;
  if (!take(d)) return rc;
  R.bar[bar] = (tmpl_t){.ops = out->ops, .ptr0 = out->ptr ? out->ptr - off : NULL, .flags = out->flags, .have = 1};
  give();
  out->ptr = NULL;   // every access through the recorder
  out->ops = &r_bar_ops;
  return rc;
}
static int r_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  if (!take(d)) return R.inner->dma_alloc(d, size, out);
  icd_dma_t in;
  memset(&in, 0, sizeof(in));
  int rc = R.inner->dma_alloc(d, size, &in);
  if (rc != ICD_OK) { failed("a DMA allocation", rc); give(); *out = in; return rc; }
  in.view.dev = d;
  int id = -1;
  for (int i = 0; i < REC_MAX_MEM; i++) if (!R.mem[i].used) { id = i; break; }
  if (id < 0) {
    // no id left for this buffer: it is handed out as the backend made it, and the recording ends
    stop("more than %d DMA buffers", REC_MAX_MEM);
    give();
    *out = in;
    return rc;
  }
  R.mem[id].inner = in;
  R.mem[id].used = 1;
  if (id >= R.nmem) R.nmem = id + 1;
  // the replay hands a buffer back as one run of pages from its first: a buffer that is not one run cannot be replayed
  for (size_t i = 1; R.active && i < in.npages; i++)
    if (in.pages[i] != in.pages[0] + i * 0x1000)
      stop("DMA buffer %d (%zu bytes) is not one contiguous run of pages (page %zu at %#llx after %#llx); the replay "
           "would hand it back contiguous", id, size, i, (unsigned long long)in.pages[i], (unsigned long long)in.pages[0]);
  if (in.npages) op_line(K_DMA, "dma mem:%d %#zx %zu %#llx", id, size, in.npages, (unsigned long long)in.pages[0]);
  else stop("a DMA buffer with no pages");
  give();
  *out = in;
  out->view = (icd_bar_t){.ptr = NULL, .base = 0, .size = in.view.size, .index = id, .flags = ICD_WIN_HOST, .dev = d, .ops = &r_bar_ops};
  return rc;
}
static void r_dma_free(icd_dev_t *d, icd_dma_t *dma) {
  int id = dma->view.ops == &r_bar_ops ? dma->view.index : -1;
  if (id >= 0 && id < REC_MAX_MEM && R.mem[id].used) {
    R.inner->dma_free(d, &R.mem[id].inner);   // what the backend handed out, its own view included
    memset(&R.mem[id], 0, sizeof(R.mem[id]));
    return;
  }
  R.inner->dma_free(d, dma);
}
static int r_fence(icd_dev_t *d) { return R.inner->fence(d); }   // not an operation of the trace (the replay's consumes none)
// unlocked: the backend's quiesce is config ops on d, which come back through r_cfg_rd / r_cfg_wr and are recorded there
static int r_quiesce(icd_dev_t *d) { return R.inner->quiesce(d); }
static int r_reset(icd_dev_t *d) {
  if (!take(d)) return R.inner->reset(d);
  int rc = R.inner->reset(d);
  if (rc == ICD_OK) op_line(K_RESET, "reset");
  else failed("a reset", rc);
  give();
  return rc;
}
static void r_on_lost(icd_dev_t *d) {
  if (R.inner->on_lost) R.inner->on_lost(d);
}
static void r_close(icd_dev_t *d) {
  const struct icd_dev_ops *inner = R.inner;
  if (!icd_foreign(d)) {
    icd_record_finish();
    icd_lock_fini(&R.lock);
    R.lock_ready = 0;
  }
  R.dev = NULL;
  inner->close(d);
}
// cfg_rd_timed NULL: a timed config read comes through r_cfg_rd and is written as the plain cfgr line it always was, so a
// trace does not say which reads were on a wall-clock cadence (the replay is told that by the driver, not the trace)
static const struct icd_dev_ops r_ops = {r_cfg_rd, r_cfg_wr, r_bar_info, r_bar_open, r_dma_alloc, r_dma_free,
                                         r_fence, r_quiesce, r_reset, r_close, r_on_lost, NULL};

// ---- start and finish ----
static void at_exit(void) {
  // the opener only, and never after the crash handler: a crashed run leaves its .part files and no trace
  if (!R.dev || icd_foreign(R.dev) || atomic_load(&icd_crashed)) return;
  if (R.active) icd_record_finish();
}

int icd_record_start(icd_dev_t *d, const char *prefix, const char *note) {
  if (!d || !prefix || !*prefix) return icd_fail(ICD_EINVAL, "record: no device or no prefix");
  if (R.dev || R.active) return icd_fail(ICD_EINVAL, "record: a recording is already running in this process");
  if (icd_foreign(d)) return icd_fail(ICD_EFORK, "record: this process did not open the session");
  if (d->ops == &r_ops) return icd_fail(ICD_EINVAL, "record: this session is being recorded already");
  uint64_t max_mb = 4096;
  const char *m = getenv("ICUDA_RECORD_MAX_MB");
  if (m && *m) {
    char *e;
    errno = 0;
    unsigned long long v = strtoull(m, &e, 10);
    if (errno || *e || m[0] < '0' || m[0] > '9' || v < 1 || v > (1ull << 20))
      return icd_fail(ICD_EINVAL, "record: ICUDA_RECORD_MAX_MB=%s is not a number of megabytes from 1 to 1048576", m);
    max_mb = v;
  }
  memset(&R, 0, sizeof(R));
  R.max_bytes = max_mb << 20;
  if (snprintf(R.tfin, sizeof(R.tfin), "%s.trace", prefix) >= (int)sizeof(R.tfin) ||
      snprintf(R.bfin, sizeof(R.bfin), "%s.blob", prefix) >= (int)sizeof(R.bfin) ||
      snprintf(R.tpart, sizeof(R.tpart), "%s.trace.part", prefix) >= (int)sizeof(R.tpart) ||
      snprintf(R.bpart, sizeof(R.bpart), "%s.blob.part", prefix) >= (int)sizeof(R.bpart))
    return icd_fail(ICD_EINVAL, "record: the prefix is too long");
  if (!access(R.tfin, F_OK) || !access(R.bfin, F_OK))
    return icd_fail(ICD_EINVAL, "record: %s.trace or .blob exists already; a recording never replaces one", prefix);
  // Exclusive creation preserves a previous or concurrent recording, including its unfinished parts.
  // Track ownership separately: a failed second open must not remove somebody else's blob part.
  int tfd = open(R.tpart, O_WRONLY | O_CREAT | O_EXCL, 0600);
  int bfd = -1, own_trace = tfd >= 0, own_blob = 0;
  if (tfd >= 0) {
    bfd = open(R.bpart, O_WRONLY | O_CREAT | O_EXCL, 0600);
    own_blob = bfd >= 0;
  }
  if (tfd >= 0 && bfd >= 0) {
    R.trace = fdopen(tfd, "w");
    if (R.trace) tfd = -1;
    R.blob = fdopen(bfd, "wb");
    if (R.blob) bfd = -1;
  }
  if (!R.trace || !R.blob) {
    int e = errno;
    if (R.trace) fclose(R.trace); else if (tfd >= 0) close(tfd);
    if (R.blob) fclose(R.blob); else if (bfd >= 0) close(bfd);
    if (own_trace) unlink(R.tpart);
    if (own_blob) unlink(R.bpart);
    memset(&R, 0, sizeof(R));
    return icd_fail(ICD_EINVAL, "record: cannot create %s.trace.part / .blob.part: %s", prefix, strerror(e));
  }
  R.active = 1;
  // The header. Every line is a comment to the replay; none may contain "submission: recorded", which the replay looks
  // for on every line (pci_replay.c), because this recorder does not see work submission (the ring is host memory
  // written through raw pointers).
  line("# tinynv-trace v1\n");
  line("# icuda-record v1: recorded by libicuda's transport (pci_record.c), backend %s%s%s\n", d->name, note ? ", " : "",
       note ? note : "");
  if (d->caps & ICD_CAP_LIVE) line("# icuda-record: live\n");
  // the knobs that steer the driver's sequence, so the replay can run under the same ones (test_dev applies them).
  // TINYNV_SOCKET and TINYNV_FW_DIR are paths and steer nothing the trace holds: left out.
  for (char **e = environ; e && *e; e++)
    if (!strncmp(*e, "TINYNV_", 7) && strncmp(*e, "TINYNV_SOCKET=", 14) && strncmp(*e, "TINYNV_FW_DIR=", 14)) {
      const char *v = *e;
      int clean = 1;
      for (const char *p = v; *p; p++) if (*p < 0x20 || *p > 0x7e) clean = 0;
      if (clean && strlen(v) < 200) line("# env %s\n", v);
    }
  line("# work submission is not in this trace: rings, semaphores and staging buffers are written through raw pointers\n");
  if (!R.active) { memset(&R, 0, sizeof(R)); return icd_fail(ICD_EINVAL, "record: writing the header failed"); }
  icd_lock_init(&R.lock);
  R.lock_ready = 1;
  R.inner = d->ops;
  R.dev = d;
  d->ops = &r_ops;   // from here every op of the session goes through the recorder
  static int registered;
  if (!registered) { if (atexit(at_exit)) icd_say("record: atexit refused the finish; call icd_record_finish or icd_close"); registered = 1; }
  icd_say("record: recording this session to %s (finished at exit, or at close)", R.tpart);
  return ICD_OK;
}

int icd_record_finish(void) {
  if (!R.dev || !R.active) return icd_fail(ICD_EINVAL, "record: no recording is running%s%s", *R.why ? ": " : "", R.why);
  if (icd_foreign(R.dev)) return icd_fail(ICD_EFORK, "record: this process did not open the session");
  int held = R.lock_ready && icd_lock(&R.lock, R.dev) == 1;
  flush_pending();
  size_t reads = R.counts[K_MMIOR] + R.counts[K_MEMR], writes = R.counts[K_MMIOW] + R.counts[K_MEMW];
  line("# %zu operations (%zu lines): %zu reads, %zu writes, %zu config, %zu dma, %zu resets; %llu blob bytes\n",
       reads + writes + R.counts[K_CFGR] + R.counts[K_CFGW] + R.counts[K_BARI] + R.counts[K_DMA] + R.counts[K_RESET], R.nops,
       reads, writes, R.counts[K_CFGR] + R.counts[K_CFGW], R.counts[K_DMA], R.counts[K_RESET], (unsigned long long)R.blob_off);
  line("# icuda-record: complete\n");
  int rc = ICD_OK;
  if (R.active) {
    if (fflush(R.trace) || fflush(R.blob) || fsync(fileno(R.trace)) || fsync(fileno(R.blob))) stop("flushing the trace failed: %s", strerror(errno));
  }
  if (R.active) {
    int bad = fclose(R.trace) != 0;
    bad |= fclose(R.blob) != 0;
    R.trace = R.blob = NULL;
    // Publish without replacing any destination. Keep both parts until the trace is linked: the trace is the
    // completion marker, and the blob's part lets us identify our own published blob if the trace link fails.
    int blob_published = 0;
    if (!bad && link(R.bpart, R.bfin) == 0) blob_published = 1;
    else bad = 1;
    if (!bad && link(R.tpart, R.tfin)) bad = 1;
    if (bad) {
      int e = errno;
      if (blob_published) {
        struct stat part, final;
        if (!lstat(R.bpart, &part) && !lstat(R.bfin, &final) && part.st_dev == final.st_dev && part.st_ino == final.st_ino)
          unlink(R.bfin);   // only the blob this recorder published
      }
      stop("closing or publishing the trace failed: %s", strerror(e));
      rc = icd_fail(ICD_EINVAL, "record: %s", R.why);
    } else {
      int b_unlink = unlink(R.bpart);
      int t_unlink = unlink(R.tpart);
      if (b_unlink || t_unlink)
        icd_say("record: finished, but a .part link could not be removed");
      R.active = 0;
      R.finished = 1;
      icd_say("record: finished: %s and %s (%zu lines, %llu blob bytes)", R.tfin, R.bfin, R.nops, (unsigned long long)R.blob_off);
    }
  } else rc = icd_fail(ICD_EINVAL, "record: %s", R.why);
  if (held) icd_unlock(&R.lock);
  return rc;
}

int icd_record_active(void) { return R.active; }
const char *icd_record_stopped_why(void) { return R.why; }
