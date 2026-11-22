// The null device: no card, no socket. A fake config space (GA106's ids, memory decode on, bus mastering off) and two
// BARs of anonymous host memory, so the whole transport contract - gate, bounds, latch, fork, tokens, barriers, the
// mapped-pointer path the future DriverKit backend will take - runs on any machine. ICD_NULL_RPC presents the same
// memory through ops instead of pointers, so both window paths run offline. New in iCuda (macuda's null device sat
// above the PCI layer, in tinynv.c).
#include "internal.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static const uint64_t g_bar_size[2] = {16u << 20, 32u << 20};

typedef struct {
  icd_dev_t dev;
  unsigned flags;
  uint8_t cfg[ICD_CFG_SIZE];
  uint8_t *bar[2];
  uint64_t next_iova;
  unsigned long resets, fences;
  icd_lock_t lock;   // the ops (not the mapped pointers: those are memory, as a card's BAR is) one at a time
} nul_t;

static void cfg_defaults(nul_t *n) {
  memset(n->cfg, 0, sizeof(n->cfg));
  uint32_t id = 0x250410de;
  uint16_t cmd = 0x0002;
  memcpy(n->cfg, &id, 4);
  memcpy(n->cfg + ICD_PCI_COMMAND, &cmd, 2);
}
static int u_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  nul_t *n = d->ctx;
  *v = 0;
  memcpy(v, n->cfg + off, size);   // little endian, as config space is
  return ICD_OK;
}
static int u_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  nul_t *n = d->ctx;
  memcpy(n->cfg + off, &v, size);
  return ICD_OK;
}
static int nul_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  (void)d;
  if (bar > 1) return icd_fail(ICD_REFUSED, "null: bar %d is not implemented", bar);
  *base = 0x100000000ull * (uint64_t)(bar + 1);
  *size = g_bar_size[bar];
  return ICD_OK;
}
static int u_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  nul_t *u = b->dev->ctx;
  memcpy(dst, u->bar[b->index] + b->base + off, n);
  return ICD_OK;
}
static int u_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  nul_t *u = b->dev->ctx;
  memcpy(u->bar[b->index] + b->base + off, src, n);
  return ICD_OK;
}
#define LOCKED(n, what, body) do { int lk_ = icd_lock(&(n)->lock, &(n)->dev); if (lk_ < 0) return icd_forked(&(n)->dev, "null: " what); \
                                   if (!lk_) return icd_reentered(&(n)->dev, "null: " what); \
                                   int rc_ = (body); icd_unlock(&(n)->lock); return rc_; } while (0)
static int nul_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) { nul_t *u = b->dev->ctx; LOCKED(u, "read", u_rd(b, off, dst, n)); }
static int nul_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) { nul_t *u = b->dev->ctx; LOCKED(u, "write", u_wr(b, off, src, n)); }
static const struct icd_bar_ops nul_bar_ops = {nul_rd, nul_wr, NULL, NULL};
static int nul_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  nul_t *n = d->ctx;
  (void)size;
  out->flags = ICD_WIN_DEVICE;
  out->ops = &nul_bar_ops;
  out->ptr = (n->flags & ICD_NULL_RPC) ? NULL : n->bar[bar] + off;
  return ICD_OK;
}
static int u_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  nul_t *n = d->ctx;
  size_t mapped = (size + 0xfff) & ~(size_t)0xfff, npages = mapped / 0x1000;
  void *va = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (va == MAP_FAILED) return icd_fail(ICD_EFULL, "null: no memory for %zu DMA bytes", mapped);
  uint64_t *pages = calloc(npages, sizeof(uint64_t));
  if (!pages) { munmap(va, mapped); return icd_fail(ICD_EFULL, "null: no memory for a page list"); }
  for (size_t i = 0; i < npages; i++) pages[i] = n->next_iova + i * 0x1000;
  n->next_iova += mapped + 0x10000;
  *out = (icd_dma_t){.va = va, .size = mapped, .pages = pages, .npages = npages, .ctx = n};
  out->view = (icd_bar_t){.ptr = va, .base = 0, .size = mapped, .index = -1, .flags = ICD_WIN_HOST, .dev = d, .ops = NULL};
  return ICD_OK;
}
static void nul_dma_free(icd_dev_t *d, icd_dma_t *dma) {
  (void)d;
  if (dma->va) munmap(dma->va, dma->size);
  free(dma->pages);
}
static int u_fence(icd_dev_t *d) { ((nul_t *)d->ctx)->fences++; return ICD_OK; }
static int nul_quiesce(icd_dev_t *d) { return icd_quiesce_cfg(d); }
static int nul_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) { nul_t *n = d->ctx; LOCKED(n, "config read", u_cfg_rd(d, off, size, v)); }
static int nul_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) { nul_t *n = d->ctx; LOCKED(n, "config write", u_cfg_wr(d, off, size, v)); }
static int nul_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) { nul_t *n = d->ctx; LOCKED(n, "DMA allocation", u_dma_alloc(d, size, out)); }
static int nul_fence(icd_dev_t *d) { nul_t *n = d->ctx; LOCKED(n, "fence", u_fence(d)); }
static int u_reset(icd_dev_t *d) {
  nul_t *n = d->ctx;
  n->resets++;
  uint32_t bars[6];
  memcpy(bars, n->cfg + 0x10, sizeof(bars));   // an FLR clears COMMAND; the BARs are the caller's to restore
  cfg_defaults(n);
  uint16_t cmd = 0;
  memcpy(n->cfg + ICD_PCI_COMMAND, &cmd, 2);
  memcpy(n->cfg + 0x10, bars, sizeof(bars));
  return ICD_OK;
}
static int nul_reset(icd_dev_t *d) { nul_t *n = d->ctx; LOCKED(n, "reset", u_reset(d)); }
static void nul_close(icd_dev_t *d) {
  nul_t *n = d->ctx;
  for (int b = 0; b < 2; b++) if (n->bar[b]) munmap(n->bar[b], g_bar_size[b]);
  if (!icd_foreign(d)) icd_lock_fini(&n->lock);
  free(n);
}
static const struct icd_dev_ops nul_ops = {nul_cfg_rd, nul_cfg_wr, nul_bar_info, nul_bar_open, nul_dma_alloc, nul_dma_free,
                                           nul_fence, nul_quiesce, nul_reset, nul_close, NULL, NULL};

int icd_open_null(unsigned flags, icd_dev_t **out) {
  if (!out) return ICD_EINVAL;
  *out = NULL;
  nul_t *n = calloc(1, sizeof(*n));
  if (!n) return icd_fail(ICD_EFULL, "null: out of memory");
  // not ICD_CAP_NO_DEVICE: its config space is real enough for icd_quiesce to clear and read back
  icd_dev_init(&n->dev, &nul_ops, n, "null", (flags & ICD_NULL_RPC) ? 0 : ICD_CAP_MAPPED);
  n->flags = flags;
  icd_lock_init(&n->lock);
  n->next_iova = 0x800000000ull;
  cfg_defaults(n);
  for (int b = 0; b < 2; b++) {
    void *p = mmap(NULL, g_bar_size[b], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { icd_close(&n->dev); return icd_fail(ICD_EFULL, "null: no memory for bar %d", b); }
    n->bar[b] = p;
  }
  *out = &n->dev;
  return ICD_OK;
}

// test hook: what the null device saw
void icd_null_counts(icd_dev_t *d, unsigned long *resets, unsigned long *fences) {
  nul_t *n = d && d->ops == &nul_ops ? d->ctx : NULL;
  if (n && icd_lock(&n->lock, &n->dev) != 1) n = NULL;   // a forked child (or a re-entry) reads zeros, never waits
  if (resets) *resets = n ? n->resets : 0;
  if (fences) *fences = n ? n->fences : 0;
  if (n) icd_unlock(&n->lock);
}
