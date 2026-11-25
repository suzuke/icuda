// Ported from macuda 523fe40 cuda-shim/libtinynv/src/pci_replay.c (audit verdict: keep, fix L13).


// Ops keep macuda's semantics under the status-returning interface
// Matching is semantic, not positional, exactly as in macuda.
#include "../include/icuda_replay.h"
#include "internal.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { OP_CFGR, OP_CFGW, OP_BARI, OP_MMIOR, OP_MMIOW, OP_MEMR, OP_MEMW, OP_DMA, OP_RESET, OP_OTHER } opkind_t;

typedef struct {
  opkind_t kind;
  int res;
  uint64_t off, len, blob_off, hash, val, arg;
  int count;
  int line;
} rop_t;


typedef struct { int res, used, written_since_read, read; uint64_t off, hash, val, len; size_t forgiven; } held_t;

typedef struct {
  rop_t *ops;
  size_t nops, cursor;
  int served;
  uint8_t *blob;
  size_t blob_len;
  size_t window;
  int submission_recorded;
  int live;
  int echo;
  size_t consumed, skipped, skipped_writes, divergences;
  size_t ops_done;
  size_t ngaps, gap_ops;
  int expect_line[8];
  const char *expect_why[8];
  unsigned char expect_hit[8];
  size_t nexpect, expected_diffs;
  size_t forgiven_readbacks;
  size_t timed_held;
  int forgiven[64], forgiven_res[64];
  uint64_t forgiven_off[64];
  unsigned char forgiven_is_bar_query[64];
  size_t nforgiven;
  held_t *held;
  size_t nheld, held_cap;
  int books_broken, oom;
  char first_divergence[256];
  icd_lock_t lock;
  icd_dev_t dev;
} replay_t;

static const char *kind_name(opkind_t k) {
  static const char *names[] = {"a config read", "a config write", "a window query", "a register read", "a register write",
                                "a memory read", "a memory write", "an allocation", "a reset", "something else"};
  return names[k];
}

static opkind_t kind_of(const char *s) {
  static const char *names[] = {"cfgr", "cfgw", "bari", "mmior", "mmiow", "memr", "memw", "dma", "reset"};
  for (int k = 0; k < OP_OTHER; k++) if (!strcmp(s, names[k])) return (opkind_t)k;
  return OP_OTHER;
}


static int num(const char *s, uint64_t *v) {
  if (!s || *s < '0' || *s > '9') return 0;
  char *e;
  errno = 0;
  unsigned long long x = strtoull(s, &e, 0);
  if (errno || *e) return 0;
  *v = x;
  return 1;
}
static int dec(const char *s, uint64_t max, uint64_t *v) {
  if (!s || *s < '0' || *s > '9') return 0;
  char *e;
  errno = 0;
  unsigned long long x = strtoull(s, &e, 10);
  if (errno || *e || x > max) return 0;
  *v = x;
  return 1;
}

static int res_of(const char *tok, int *res) {
  uint64_t v;
  if ((strncmp(tok, "bar:", 4) && strncmp(tok, "mem:", 4)) || !dec(tok + 4, ICD_REPLAY_MAX_RES, &v)) return 0;
  *res = (int)v;
  return 1;
}


static int parse_line(char *line, int lineno, rop_t *op) {
  char *save = NULL, *tok = strtok_r(line, " \t\r", &save);
  if (!tok || *tok == '#') return 0;
  memset(op, 0, sizeof(*op));
  op->line = lineno;
  op->count = 1;
  op->res = -1;
  op->kind = kind_of(tok);
  if (op->kind == OP_OTHER) return 0;
  char *f[8];
  int n = 0;
  while (n < 8 && (f[n] = strtok_r(NULL, " \t\r", &save)) != NULL) {
    if (f[n][0] == 'x' && f[n][1] >= '1' && f[n][1] <= '9') {
      uint64_t c;
      if (!dec(f[n] + 1, ICD_REPLAY_MAX_COUNT, &c)) return -1;
      op->count = (int)c;
      break;
    }
    n++;
  }
  uint64_t r;
  switch (op->kind) {
  case OP_CFGR: case OP_CFGW:
    return n >= 3 && num(f[0], &op->off) && num(f[1], &op->len) && num(f[2], &op->val) ? 1 : -1;
  case OP_BARI:
    if (n < 3 || !num(f[0], &r) || r >= ICD_MAX_BARS || !num(f[1], &op->val) || !num(f[2], &op->len)) return -1;
    op->res = (int)r;
    return 1;
  case OP_MMIOR: case OP_MEMR:
    return n >= 5 && res_of(f[0], &op->res) && num(f[1], &op->off) && num(f[2], &op->len) && num(f[3], &op->blob_off) &&
           num(f[4], &op->hash) ? 1 : -1;
  case OP_MMIOW: case OP_MEMW:
    return n >= 4 && res_of(f[0], &op->res) && num(f[1], &op->off) && num(f[2], &op->len) && num(f[3], &op->hash) ? 1 : -1;
  case OP_DMA:
    if (n < 3 || !res_of(f[0], &op->res) || !num(f[1], &op->len) || !num(f[2], &op->arg)) return -1;
    if (op->arg < 1 || op->arg > ICD_DMA_MAX / 0x1000) return -1;
    if (op->len < 1 || op->len > op->arg * 0x1000) return -1;
    if (n > 3 && !num(f[3], &op->val)) return -1;
    if (op->val > UINT64_MAX - op->arg * 0x1000) return -1;
    return 1;
  case OP_RESET: return 1;
  default: return 0;
  }
}


static uint64_t fnv1a(const void *data, size_t n) {
  const uint8_t *p = data;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}
static int blob_has(const replay_t *r, const rop_t *op) { return op->len <= r->blob_len && op->blob_off <= r->blob_len - op->len; }

static void diverge(replay_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void diverge(replay_t *r, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (!r->divergences) vsnprintf(r->first_divergence, sizeof(r->first_divergence), fmt, ap);
  va_end(ap);
  if (getenv("TINYNV_REPLAY_ALL")) {
    va_start(ap, fmt);
    fprintf(stderr, "libicuda: replay divergence %zu: ", r->divergences + 1);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
  }
  r->divergences++;
}

static int is_write(opkind_t k) { return k == OP_MMIOW || k == OP_MEMW || k == OP_CFGW; }


static void audit(replay_t *r, const char *where) {
  if (r->books_broken) return;
  size_t want = r->ops_done + r->skipped + r->gap_ops;
  if (r->cursor == want) return;
  r->books_broken = 1;
  diverge(r, "the replay's books do not balance after %s: cursor %zu, but %zu finished + %zu stepped over + %zu gapped = %zu."
             " some path moved the cursor without accounting for it",
          where, r->cursor, r->ops_done, r->skipped, r->gap_ops, want);
}


static int is_query_of(const replay_t *r, opkind_t k) { return k == OP_MMIOR || k == OP_MEMR || k == OP_BARI || (r->live && k == OP_CFGR); }
static uint64_t answer_of(const rop_t *op) {
  return op->kind == OP_BARI ? op->val ^ (op->len * 0x9e3779b97f4a7c15ull) : op->kind == OP_CFGR ? op->val ^ (op->len << 40) : op->hash;
}

static size_t held_slot(const replay_t *r, int res, uint64_t off) {
  uint64_t h = ((uint64_t)res * 0x9e3779b97f4a7c15ull) ^ (off * 0xff51afd7ed558ccdull);
  size_t mask = r->held_cap - 1, i = (size_t)(h >> 32) & mask;
  while (r->held[i].used && (r->held[i].res != res || r->held[i].off != off)) i = (i + 1) & mask;
  return i;
}
static int held_grow(replay_t *r) {
  size_t old_cap = r->held_cap, cap = old_cap ? old_cap * 2 : 1024;
  held_t *old = r->held, *nw = cap > old_cap ? calloc(cap, sizeof(*nw)) : NULL;
  if (!nw) {
    if (!r->oom) diverge(r, "replay: out of memory for the table of places read");
    r->oom = 1;
    return -1;
  }
  r->held = nw;
  r->held_cap = cap;
  for (size_t i = 0; i < old_cap; i++)
    if (old[i].used) r->held[held_slot(r, old[i].res, old[i].off)] = old[i];
  free(old);
  return 0;
}
static int already_held(replay_t *r, const rop_t *sk) {
  if (!r->held_cap || !is_query_of(r, sk->kind)) return 0;
  size_t i = held_slot(r, sk->res, sk->off);
  return r->held[i].used && r->held[i].hash == answer_of(sk);
}
static void remember(replay_t *r, const rop_t *op) {
  if (!is_query_of(r, op->kind) && !is_write(op->kind)) return;
  if ((!r->held_cap || (r->nheld + 1) * 4 >= r->held_cap * 3) && held_grow(r)) return;
  size_t i = held_slot(r, op->res, op->off);
  if (!r->held[i].used) { r->held[i].used = 1; r->held[i].res = op->res; r->held[i].off = op->off; r->nheld++; }
  if (is_write(op->kind)) { r->held[i].written_since_read = 1; return; }
  r->held[i].written_since_read = 0;
  r->held[i].read = 1;
  r->held[i].hash = answer_of(op);
  r->held[i].val = op->val;
  r->held[i].len = op->len;
}


static rop_t *take_matching(replay_t *r, opkind_t kind, int res, uint64_t off, int any_place) {
  audit(r, "arriving at an operation");
  size_t start_cursor = r->cursor;
  for (size_t i = r->cursor; i < r->nops && i - r->cursor < r->window; i++) {
    rop_t *op = &r->ops[i];
    if (op->kind != kind || (!any_place && (op->res != res || op->off != off))) continue;
    for (size_t j = r->cursor; j < i; j++) {
      rop_t *sk = &r->ops[j];
      if (is_write(sk->kind)) {
        r->skipped_writes++;
        diverge(r, "line %d: the recording writes %llu bytes to %s:%d at %#llx and we never did", sk->line,
                (unsigned long long)sk->len, sk->kind == OP_MEMW ? "mem" : sk->kind == OP_CFGW ? "cfg" : "bar", sk->res,
                (unsigned long long)sk->off);
      } else if (already_held(r, sk)) {
        size_t slot = held_slot(r, sk->res, sk->off);
        if (r->held[slot].written_since_read) r->forgiven_readbacks++;
        r->held[slot].forgiven++;
        if (r->nforgiven < sizeof(r->forgiven) / sizeof(*r->forgiven)) {
          r->forgiven[r->nforgiven] = sk->line;
          r->forgiven_res[r->nforgiven] = sk->res;
          r->forgiven_off[r->nforgiven] = sk->off;
          r->forgiven_is_bar_query[r->nforgiven] = sk->kind == OP_BARI;
        }
        r->nforgiven++;
        continue;
      } else if (sk->kind != op->kind || sk->res != op->res || sk->off != op->off) {
        diverge(r, "line %d: the recording asks %s:%d at %#llx (%llu bytes) and we never did; it is not something the "
                   "driver already holds, so it is a difference in what it looked at",
                sk->line, sk->kind == OP_MEMR ? "mem" : "bar", sk->res, (unsigned long long)sk->off, (unsigned long long)sk->len);
      }
    }
    if (i != r->cursor) { r->skipped += i - r->cursor; r->served = 0; }
    r->cursor = i;
    r->consumed++;
    if (++r->served >= op->count) { r->cursor = i + 1; r->served = 0; r->ops_done++; }
    if (r->echo)
      fprintf(stderr, "    replay: %s %s:%d at %#llx matched line %d%s\n", kind_name(op->kind),
              op->kind == OP_MEMR || op->kind == OP_MEMW ? "mem" : "bar", op->res, (unsigned long long)op->off, op->line,
              i == start_cursor ? "" : " (after stepping over some)");
    remember(r, op);
    audit(r, "taking an operation");
    return op;
  }
  return NULL;
}
static rop_t *take(replay_t *r, opkind_t kind, int res, uint64_t off) { return take_matching(r, kind, res, off, 0); }
static rop_t *take_next(replay_t *r, opkind_t kind) { return take_matching(r, kind, -1, 0, 1); }

static int u_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  replay_t *r = d->ctx;
  rop_t *op = take(r, OP_CFGR, -1, off);


  if (!op) {
    diverge(r, "no recorded config read of %#x (size %u) near line %d", off, size, r->cursor < r->nops ? r->ops[r->cursor].line : -1);
    *v = 0xffffffffu;
    return ICD_OK;
  }
  if (op->len != size) {
    diverge(r, "line %d: config read of %#x was %llu bytes, we read %u", op->line, off,
            (unsigned long long)op->len, size);

    if (r->held_cap) r->held[held_slot(r, -1, off)].read = 0;
  }
  *v = (uint32_t)op->val;
  return ICD_OK;
}


static int u_cfg_rd_timed(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  replay_t *r = d->ctx;
  if (r->live && r->held_cap) {
    held_t *h = &r->held[held_slot(r, -1, off)];
    if (h->used && h->read && !h->written_since_read && h->len == size) {
      *v = (uint32_t)h->val;
      r->timed_held++;
      return ICD_OK;
    }
  }
  return u_cfg_rd(d, off, size, v);
}
static int u_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t val) {
  replay_t *r = d->ctx;
  rop_t *op = take(r, OP_CFGW, -1, off);
  if (!op) diverge(r, "config write of %#x to %#x is not in the trace", val, off);
  else if (op->len != size || op->val != val)
    diverge(r, "line %d: config %#x was written %#llx (%llu bytes), we wrote %#x (%u bytes)", op->line, off,
            (unsigned long long)op->val, (unsigned long long)op->len, val, size);

  if (r->held_cap) {
    uint32_t start = off >= 3 ? off - 3 : 0;
    for (uint32_t at = start; at < off + size; at++) {
      held_t *h = &r->held[held_slot(r, -1, at)];
      if (h->used && h->read && h->len > off - (at < off ? at : off)) h->written_since_read = 1;
    }
  }
  return ICD_OK;
}
static int u_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  replay_t *r = d->ctx;
  rop_t *op = take(r, OP_BARI, bar, 0);
  if (!op) return icd_fail(ICD_REFUSED, "replay: bar %d was never sized in the trace", bar);
  *base = op->val;
  *size = op->len;
  return ICD_OK;
}

static int u_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  replay_t *r = b->dev->ctx;
  opkind_t kind = (b->flags & ICD_WIN_HOST) ? OP_MEMR : OP_MMIOR;
  uint64_t at = b->base + off;
  rop_t *op = take(r, kind, b->index, at);
  if (!op || !blob_has(r, op)) {
    diverge(r, "no recorded read of %s:%d at %#llx (%zu bytes) near line %d, where the recording is doing %s",
            kind == OP_MEMR ? "mem" : "bar", b->index, (unsigned long long)at, n, r->cursor < r->nops ? r->ops[r->cursor].line : -1,
            r->cursor < r->nops ? kind_name(r->ops[r->cursor].kind) : "nothing");
    memset(dst, 0xff, n);
    return ICD_OK;
  }
  if (op->len != n) diverge(r, "line %d: recorded read is %llu bytes, we asked for %zu", op->line, (unsigned long long)op->len, n);
  size_t k = n < op->len ? n : (size_t)op->len;
  memcpy(dst, r->blob + op->blob_off, k);
  if (k < n) memset((uint8_t *)dst + k, 0xff, n - k);
  return ICD_OK;
}
static int u_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  replay_t *r = b->dev->ctx;
  opkind_t kind = (b->flags & ICD_WIN_HOST) ? OP_MEMW : OP_MMIOW;
  uint64_t at = b->base + off;
  rop_t *op = take(r, kind, b->index, at);
  if (!op) {
    diverge(r, "write to %s:%d at %#llx is not in the trace", kind == OP_MEMW ? "mem" : "bar", b->index, (unsigned long long)at);
    return ICD_OK;
  }
  uint64_t h = fnv1a(src, n);
  if (op->len != n) diverge(r, "line %d: recorded write is %llu bytes, we wrote %zu", op->line, (unsigned long long)op->len, n);
  else if (op->hash != h) {
    for (size_t i = 0; i < r->nexpect; i++)
      if (r->expect_line[i] == op->line) {
        r->expect_hit[i] = 1;
        r->expected_diffs++;
        if (getenv("TINYNV_REPLAY_ALL"))
          fprintf(stderr, "libicuda: replay declared difference at line %d (%s): recorded %#llx, ours %#llx\n", op->line,
                  r->expect_why[i], (unsigned long long)op->hash, (unsigned long long)h);
        return ICD_OK;
      }
    diverge(r, "line %d: %s:%d at %#llx differs (recorded %#llx, ours %#llx)", op->line, kind == OP_MEMW ? "mem" : "bar",
            b->index, (unsigned long long)at, (unsigned long long)op->hash, (unsigned long long)h);
  }
  return ICD_OK;
}
#define LOCKED(r, what, body) do { int lk_ = icd_lock(&(r)->lock, &(r)->dev); if (lk_ < 0) return icd_forked(&(r)->dev, "replay: " what); \
                                   if (!lk_) return icd_reentered(&(r)->dev, "replay: " what); \
                                   int rc_ = (body); icd_unlock(&(r)->lock); return rc_; } while (0)
static int rp_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) { replay_t *r = b->dev->ctx; LOCKED(r, "read", u_rd(b, off, dst, n)); }
static int rp_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) { replay_t *r = b->dev->ctx; LOCKED(r, "write", u_wr(b, off, src, n)); }
static const struct icd_bar_ops rp_bar_ops = {rp_rd, rp_wr, NULL, NULL};

static int rp_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  (void)d; (void)bar; (void)off; (void)size;
  out->ptr = NULL;
  out->flags = ICD_WIN_DEVICE;
  out->ops = &rp_bar_ops;
  return ICD_OK;
}
static int u_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  replay_t *r = d->ctx;
  rop_t *op = take_next(r, OP_DMA);
  if (!op) return icd_fail(ICD_REFUSED, "replay: no recorded dma allocation left for %zu bytes", size);
  if (op->len != size) diverge(r, "line %d: recorded dma is %llu bytes, we asked for %zu", op->line, (unsigned long long)op->len, size);

  if (op->arg < (size + 0xfff) / 0x1000)
    return icd_fail(ICD_REFUSED, "replay: line %d: the recorded dma has %llu pages, %zu bytes were asked for", op->line,
                    (unsigned long long)op->arg, size);
  size_t npages = (size_t)op->arg;
  void *va = calloc(npages, 0x1000);
  uint64_t *pages = calloc(npages, sizeof(uint64_t));
  if (!va || !pages) { free(va); free(pages); return icd_fail(ICD_EFULL, "replay: no memory for a %zu-page dma buffer", npages); }
  for (size_t i = 0; i < npages; i++) pages[i] = op->val + i * 0x1000;
  *out = (icd_dma_t){.va = va, .size = npages * 0x1000, .pages = pages, .npages = npages, .ctx = r};

  out->view = (icd_bar_t){.ptr = NULL, .base = 0, .size = out->size, .index = op->res, .flags = ICD_WIN_HOST, .dev = d, .ops = &rp_bar_ops};
  return ICD_OK;
}
static void rp_dma_free(icd_dev_t *d, icd_dma_t *dma) {
  (void)d;
  free(dma->pages);
  free(dma->va);
}
static int rp_fence(icd_dev_t *d) { (void)d; return ICD_OK; }


static int rp_quiesce(icd_dev_t *d) { return icd_quiesce_cfg(d); }
static int u_reset(icd_dev_t *d) {
  replay_t *r = d->ctx;
  if (!take(r, OP_RESET, -1, 0)) diverge(r, "a reset that the trace does not contain");
  return ICD_OK;
}
static int rp_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) { replay_t *r = d->ctx; LOCKED(r, "config read", u_cfg_rd(d, off, size, v)); }
static int rp_cfg_rd_timed(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) { replay_t *r = d->ctx; LOCKED(r, "config read", u_cfg_rd_timed(d, off, size, v)); }
static int rp_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) { replay_t *r = d->ctx; LOCKED(r, "config write", u_cfg_wr(d, off, size, v)); }
static int rp_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) { replay_t *r = d->ctx; LOCKED(r, "bar query", u_bar_info(d, bar, base, size)); }
static int rp_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) { replay_t *r = d->ctx; LOCKED(r, "DMA allocation", u_dma_alloc(d, size, out)); }
static int rp_reset(icd_dev_t *d) { replay_t *r = d->ctx; LOCKED(r, "reset", u_reset(d)); }
static void rp_free(replay_t *r) {
  free(r->ops);
  free(r->blob);
  free(r->held);
  free(r);
}
static void rp_close(icd_dev_t *d) {
  replay_t *r = d->ctx;
  if (!icd_foreign(d)) icd_lock_fini(&r->lock);
  rp_free(r);
}
static const struct icd_dev_ops rp_ops = {rp_cfg_rd, rp_cfg_wr, rp_bar_info, rp_bar_open, rp_dma_alloc, rp_dma_free,
                                          rp_fence, rp_quiesce, rp_reset, rp_close, NULL, rp_cfg_rd_timed};
static replay_t *as_replay(icd_dev_t *d) { return d && d->ops == &rp_ops ? d->ctx : NULL; }


static int read_line(FILE *f, char *b, size_t cap) {
  size_t n = 0;
  int c, cut = 0, any = 0;
  while ((c = getc_unlocked(f)) != EOF) {
    any = 1;
    if (c == '\n') break;
    if (n < cap - 1) b[n++] = (char)c;
    else cut = 1;
  }
  b[n] = 0;
  if (cut) {
    while (n && b[n - 1] != ' ' && b[n - 1] != '\t') n--;
    b[n] = 0;
  }
  return any;
}

static int open_fail(replay_t *r, FILE *f, const char *fmt, const char *path, int line) {
  if (f) fclose(f);
  rp_free(r);
  return icd_fail(ICD_EINVAL, fmt, path, line);
}

int icd_open_replay(const char *prefix, icd_dev_t **out) {
  if (!out || !prefix) return ICD_EINVAL;
  *out = NULL;
  char path[1024];
  replay_t *r = calloc(1, sizeof(replay_t));
  if (!r) return icd_fail(ICD_EFULL, "replay: out of memory");
  r->window = ICD_REPLAY_DEFAULT_WINDOW;
  const char *w = getenv("TINYNV_REPLAY_WINDOW");
  uint64_t wv;
  if (w && *w) {
    if (dec(w, ICD_REPLAY_MAX_WINDOW, &wv) && wv >= 1) r->window = (size_t)wv;
    else icd_say("replay: TINYNV_REPLAY_WINDOW=%s is not 1 to %u; using %u", w, ICD_REPLAY_MAX_WINDOW, ICD_REPLAY_DEFAULT_WINDOW);
  }
  r->echo = getenv("TINYNV_REPLAY_ECHO") != NULL;

  if (snprintf(path, sizeof(path), "%s.trace", prefix) >= (int)sizeof(path)) return open_fail(r, NULL, "replay: %s: prefix too long (%d)", prefix, 0);
  FILE *f = fopen(path, "r");
  if (!f) return open_fail(r, NULL, "replay: %s: cannot open (%d)", path, errno);
  size_t cap = 1 << 14;
  r->ops = malloc(cap * sizeof(rop_t));
  char *line = malloc(ICD_REPLAY_MAX_LINE);
  if (!r->ops || !line) { free(line); return open_fail(r, f, "replay: %s: out of memory (%d)", path, 0); }
  int lineno = 0;
  flockfile(f);
  while (read_line(f, line, ICD_REPLAY_MAX_LINE)) {
    if (lineno == INT32_MAX) { funlockfile(f); free(line); return open_fail(r, f, "replay: %s: too many lines (%d)", path, lineno); }
    lineno++;
    if (strstr(line, "submission: recorded")) r->submission_recorded = 1;
    if (!strncmp(line, "# icuda-record: live", 20)) r->live = 1;
    rop_t op;
    int p = parse_line(line, lineno, &op);
    if (p == 0) continue;
    if (p < 0) { funlockfile(f); free(line); return open_fail(r, f, "replay: %s: line %d is a known operation that does not parse within bounds", path, lineno); }
    if (r->nops == ICD_REPLAY_MAX_OPS) { funlockfile(f); free(line); return open_fail(r, f, "replay: %s: more operations than the bound (line %d)", path, lineno); }
    if (r->nops == cap) {
      rop_t *g = realloc(r->ops, cap * 2 * sizeof(rop_t));
      if (!g) { funlockfile(f); free(line); return open_fail(r, f, "replay: %s: out of memory at line %d", path, lineno); }
      r->ops = g;
      cap *= 2;
    }
    r->ops[r->nops++] = op;
  }
  int rerr = ferror(f);
  funlockfile(f);
  free(line);
  fclose(f);
  if (rerr) return open_fail(r, NULL, "replay: %s: read error (%d)", path, 0);

  snprintf(path, sizeof(path), "%s.blob", prefix);
  if ((f = fopen(path, "rb"))) {
    long len = -1;
    if (fseek(f, 0, SEEK_END) == 0) len = ftell(f);
    if (len < 0 || fseek(f, 0, SEEK_SET)) return open_fail(r, f, "replay: %s: cannot size it (%d)", path, errno);
    r->blob_len = (size_t)len;
    r->blob = malloc(r->blob_len ? r->blob_len : 1);
    if (!r->blob) return open_fail(r, f, "replay: %s: out of memory (%d)", path, 0);
    if (fread(r->blob, 1, r->blob_len, f) != r->blob_len) return open_fail(r, f, "replay: %s: short read (%d)", path, 0);
    fclose(f);
  }
  if (!r->nops) return open_fail(r, NULL, "replay: %s has no operations (%d)", prefix, 0);
  icd_lock_init(&r->lock);


  icd_dev_init(&r->dev, &rp_ops, r, "replay", (r->live ? ICD_CAP_LIVE : ICD_CAP_NO_DEVICE) | ICD_CAP_REPLAY_CLOCK);
  *out = &r->dev;
  return ICD_OK;
}

static int u_stats(replay_t *r, icd_replay_stats_t *s) {
  audit(r, "reporting");
  *s = (icd_replay_stats_t){.ops_done = r->ops_done, .total = r->nops, .consumed = r->consumed, .skipped = r->skipped,
                            .skipped_writes = r->skipped_writes, .divergences = r->divergences, .cursor = r->cursor,
                            .ngaps = r->ngaps, .gap_ops = r->gap_ops, .nforgiven = r->nforgiven,
                            .forgiven_readbacks = r->forgiven_readbacks, .timed_held = r->timed_held, .submission_recorded = r->submission_recorded,
                            .first = r->first_divergence, .nexpect = r->nexpect, .expected_diffs = r->expected_diffs};
  for (size_t i = 0; i < r->nexpect; i++) {
    s->expect_line[i] = r->expect_line[i];
    s->expect_why[i] = r->expect_why[i];
    s->expect_hit[i] = r->expect_hit[i];
  }
  for (size_t i = 0; i < r->nforgiven && i < sizeof(s->forgiven) / sizeof(*s->forgiven); i++) {
    s->forgiven[i] = r->forgiven[i];
    s->forgiven_res[i] = r->forgiven_res[i];
    s->forgiven_off[i] = r->forgiven_off[i];
    s->forgiven_is_bar_query[i] = r->forgiven_is_bar_query[i];
  }
  return 0;
}

int icd_replay_stats(icd_dev_t *d, icd_replay_stats_t *s) {
  replay_t *r = as_replay(d);
  if (!r || !s) return -1;
  LOCKED(r, "stats", u_stats(r, s));
}
void icd_replay_break_books_for_test(icd_dev_t *d) {
  replay_t *r = as_replay(d);
  if (!r || icd_lock(&r->lock, d) != 1) return;
  if (r->cursor < r->nops) r->cursor++;
  icd_unlock(&r->lock);
}

static int u_gap(replay_t *r, int first, int last, const char *why) {
  if (r->cursor >= r->nops) { diverge(r, "gap %d..%d (%s): the trace is already spent", first, last, why); return -1; }
  if (r->ops[r->cursor].line != first) {
    diverge(r, "gap %d..%d (%s): the driver is at line %d, not %d", first, last, why, r->ops[r->cursor].line, first);
    return -1;
  }
  size_t end = r->cursor;
  while (end < r->nops && r->ops[end].line <= last) end++;
  if (!end || r->ops[end - 1].line != last) {
    diverge(r, "gap %d..%d (%s): line %d is not an operation in the trace", first, last, why, last);
    return -1;
  }
  r->gap_ops += end - r->cursor;
  r->ngaps++;
  r->cursor = end;
  r->served = 0;
  audit(r, "declaring a gap");
  return 0;
}

int icd_replay_gap(icd_dev_t *d, int first, int last, const char *why) {
  replay_t *r = as_replay(d);
  if (!r) return -1;
  LOCKED(r, "gap", u_gap(r, first, last, why));
}
static int u_expect(replay_t *r, int line, const char *why) {
  if (r->nexpect >= sizeof(r->expect_line) / sizeof(*r->expect_line)) return -1;
  for (size_t i = 0; i < r->nops; i++)
    if (r->ops[i].line == line && is_write(r->ops[i].kind)) {
      r->expect_line[r->nexpect] = line;
      r->expect_why[r->nexpect] = why;
      r->expect_hit[r->nexpect] = 0;
      r->nexpect++;
      return 0;
    }
  return 1;
}

static int by_place(const void *a, const void *b) {
  const held_t *x = a, *y = b;
  if (x->res != y->res) return x->res < y->res ? -1 : 1;
  if (x->off != y->off) return x->off < y->off ? -1 : 1;
  return 0;
}
int icd_replay_expect_write(icd_dev_t *d, int line, const char *why) {
  replay_t *r = as_replay(d);
  if (!r) return -1;
  LOCKED(r, "expect_write", u_expect(r, line, why));
}
static int u_forgiven(replay_t *r, FILE *out) {
  held_t *rows = calloc(r->nheld ? r->nheld : 1, sizeof(*rows));
  if (!rows) return -1;
  size_t n = 0;
  for (size_t i = 0; i < r->held_cap && n < r->nheld; i++) if (r->held[i].used && r->held[i].forgiven) rows[n++] = r->held[i];
  qsort(rows, n, sizeof(*rows), by_place);
  for (size_t i = 0; i < n; i++) fprintf(out, "bar:%d %#llx %zu\n", rows[i].res, (unsigned long long)rows[i].off, rows[i].forgiven);
  free(rows);
  return 0;
}

int icd_replay_forgiven_table(icd_dev_t *d, FILE *out) {
  replay_t *r = as_replay(d);
  if (!r) return -1;
  LOCKED(r, "forgiven_table", u_forgiven(r, out));
}


int icd_replay_selftest(const char *prefix, FILE *report) {
  icd_dev_t *d;
  if (icd_open_replay(prefix, &d) || !d) return -1;
  replay_t *r = d->ctx;
  size_t bad = 0, reads = 0, writes = 0, polls = 0, bytes = 0;
  const char *names[] = {"cfgr", "cfgw", "bari", "mmior", "mmiow", "memr", "memw", "dma", "reset", "other"};
  size_t by_kind[OP_OTHER + 1] = {0};
  for (size_t i = 0; i < r->nops; i++) {
    rop_t *op = &r->ops[i];
    by_kind[op->kind]++;
    if (op->count > 1) polls++;
    if (op->kind == OP_MMIOR || op->kind == OP_MEMR) {
      reads++;
      bytes += op->len;
      if (!blob_has(r, op)) {
        if (report && bad < 5) fprintf(report, "  line %d: blob range %#llx+%llu is past the %zu byte blob\n", op->line,
                                       (unsigned long long)op->blob_off, (unsigned long long)op->len, r->blob_len);
        bad++;
      } else if (fnv1a(r->blob + op->blob_off, op->len) != op->hash) {
        if (report && bad < 5) fprintf(report, "  line %d: blob bytes do not hash to the recorded value\n", op->line);
        bad++;
      }
    } else if (op->kind == OP_MMIOW || op->kind == OP_MEMW) writes++;
  }
  if (report) {
    fprintf(report, "  %zu operations", r->nops);
    for (int k = 0; k <= OP_OTHER; k++) if (by_kind[k]) fprintf(report, ", %s %zu", names[k], by_kind[k]);
    fprintf(report, "\n  %zu reads (%zu bytes of recorded data), %zu writes, %zu coalesced polls, %zu bad\n", reads, bytes, writes, polls, bad);
  }
  icd_close(d);
  return bad ? -1 : 0;
}
