#ifndef ICUDA_PCI_H
#define ICUDA_PCI_H
// libicuda's transport: the PCI boundary the driver (macuda's libtinynv, imported module by module) runs on.
// Reshaped from macuda 523fe40 cuda-shim/libtinynv/include/tinynv_pci.h per docs/audit/A-B-transport-teardown.md
// ("Interface recommendation"; findings M4, M5, M8, L1, L12, L13, H5).
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#define ICD_MAX_BARS 6
#define ICD_CFG_SIZE 4096
#define ICD_DMA_MAX (1ull << 32)
#define ICD_TIMEOUT_DEFAULT_MS 10000u
#define ICD_TIMEOUT_MS_PER_MB 50u


enum {
  ICD_OK = 0,
  ICD_REFUSED = 1,
  ICD_ELOST = -1,
  ICD_EINVAL = -2,

  ICD_EFORK = -3,
  ICD_EFULL = -4,
  ICD_EBUSY = -5,


};

enum { ICD_BM_OFF = 0,
       ICD_BM_UNKNOWN = 2 };


enum {
  ICD_ST_OK = 0,
  ICD_ST_LOST = 1,
  ICD_ST_MISUSE = 2,
  ICD_ST_FOREIGN = 3,
  ICD_ST_CRASHED = 4,
};


#define ICD_CAP_LIVE 0x1
#define ICD_CAP_MAPPED 0x2
#define ICD_CAP_OWNER_CLEARS_BM 0x4

#define ICD_CAP_NO_DEVICE 0x8
#define ICD_CAP_REPLAY_CLOCK 0x10


typedef struct icd_dev icd_dev_t;
typedef struct icd_bar icd_bar_t;
typedef struct icd_dma icd_dma_t;


typedef struct { uint64_t seq; uint64_t val; uint32_t len; int state; } icd_tok_t;


#define ICD_WIN_DEVICE 0x1


#define ICD_WIN_HOST 0x2

struct icd_bar_ops {
  int (*rd)(const icd_bar_t *b, uint64_t off, void *dst, size_t n);
  int (*wr)(const icd_bar_t *b, uint64_t off, const void *src, size_t n);
  int (*rd_issue)(const icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *t);
  int (*rd_take)(const icd_bar_t *b, icd_tok_t *t, void *dst, uint32_t len);
};


struct icd_bar {
  volatile uint8_t *ptr;
  uint64_t base;
  uint64_t size;
  int index;
  unsigned flags;
  icd_dev_t *dev;
  const struct icd_bar_ops *ops;
};


struct icd_dma {
  void *va;
  size_t size;
  uint64_t *pages;
  size_t npages;
  icd_bar_t view;
  void *ctx;
};


struct icd_dev_ops {
  int (*cfg_rd)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
  int (*cfg_wr)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v);
  int (*bar_info)(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size);
  int (*bar_open)(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out);
  int (*dma_alloc)(icd_dev_t *d, size_t size, icd_dma_t *out);
  void (*dma_free)(icd_dev_t *d, icd_dma_t *dma);
  int (*fence)(icd_dev_t *d);
  int (*quiesce)(icd_dev_t *d);
  int (*reset)(icd_dev_t *d);
  void (*close)(icd_dev_t *d);


  void (*on_lost)(icd_dev_t *d);


  int (*cfg_rd_timed)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
};

struct icd_dev {
  const struct icd_dev_ops *ops;
  void *ctx;
  const char *name;
  unsigned caps;
  uint32_t timeout_ms;
  unsigned gen;
  pid_t owner;
  _Atomic int state;
  _Atomic int claimed;
  char why[256];
  unsigned long serial;
};

extern _Atomic unsigned icd_proc_gen;


extern _Atomic unsigned long icd_session_serial;


unsigned long icd_sole_session(void);
extern _Atomic int icd_crashed;


static inline int icd_gate(icd_dev_t *d) {
  if (!d) return ICD_EINVAL;
  if (atomic_load_explicit(&icd_crashed, memory_order_relaxed)) return ICD_ELOST;
  if (atomic_load_explicit(&icd_proc_gen, memory_order_relaxed) != d->gen) return ICD_EFORK;
  if (atomic_load_explicit(&d->state, memory_order_acquire)) return ICD_ELOST;
  return ICD_OK;
}


int icd_open_tinygpu(const char *path, icd_dev_t **out);


int icd_open_tinygpu_socketpair(int fd, icd_dev_t **out);


#define ICD_NULL_RPC 0x1
int icd_open_null(unsigned flags, icd_dev_t **out);

int icd_open_replay(const char *prefix, icd_dev_t **out);
void icd_close(icd_dev_t *d);
void icd_set_timeout(icd_dev_t *d, uint32_t ms);

const char *icd_last_error(void);


int icd_state(icd_dev_t *d, char *why, size_t n);


int icd_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);


int icd_cfg_rd_timed(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
int icd_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v);
int icd_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size);


int icd_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out);

int icd_bar_sub(const icd_bar_t *b, uint64_t off, uint64_t size, icd_bar_t *out);
static inline void icd_bar_close(icd_bar_t *b) { memset(b, 0, sizeof(*b)); }
int icd_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out);
void icd_dma_free(icd_dev_t *d, icd_dma_t *dma);
int icd_fence(icd_dev_t *d);
int icd_quiesce(icd_dev_t *d);
int icd_reset(icd_dev_t *d);


static inline void icd_wmb(icd_dev_t *d) {
  __asm__ __volatile__("" ::: "memory");
  if (d && (d->caps & ICD_CAP_MAPPED)) {
#if defined(__aarch64__)
    __asm__ __volatile__("dmb oshst" ::: "memory");
#elif defined(__x86_64__)
    __asm__ __volatile__("sfence" ::: "memory");
#else
    atomic_thread_fence(memory_order_seq_cst);
#endif
  }
}


int icd_misuse(icd_bar_t *b, const char *what, uint64_t off, uint64_t n);
static inline int icd_win_fits(const icd_bar_t *b, uint64_t off, uint64_t n) { return off <= b->size && n <= b->size - off; }

static inline int icd_win_aligned(const icd_bar_t *b, uint64_t off) { return !(b->flags & ICD_WIN_DEVICE) || !(off & 3); }
static inline int icd_win_check(icd_bar_t *b, const char *what, uint64_t off, uint64_t n) {
  int g = icd_gate(b->dev);
  if (g) return g;
  if (!icd_win_fits(b, off, n) || !icd_win_aligned(b, off)) return icd_misuse(b, what, off, n);
  return ICD_OK;
}


static inline void icd_mapped_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  if (!(b->flags & ICD_WIN_DEVICE)) { memcpy(dst, (const void *)(b->ptr + off), n); return; }
  size_t i = 0;
  for (; i + 4 <= n; i += 4) { uint32_t w = *(volatile const uint32_t *)(const volatile void *)(b->ptr + off + i); memcpy((uint8_t *)dst + i, &w, 4); }
  for (; i < n; i++) ((uint8_t *)dst)[i] = b->ptr[off + i];
}
static inline void icd_mapped_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  if (!(b->flags & ICD_WIN_DEVICE)) { memcpy((void *)(b->ptr + off), src, n); return; }
  size_t i = 0;
  for (; i + 4 <= n; i += 4) { uint32_t w; memcpy(&w, (const uint8_t *)src + i, 4); *(volatile uint32_t *)(volatile void *)(b->ptr + off + i) = w; }
  for (; i < n; i++) b->ptr[off + i] = ((const uint8_t *)src)[i];
}
static inline int icd_rd(icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  int rc = icd_win_check(b, "read", off, n);
  if (rc == ICD_OK && b->ptr) { icd_mapped_rd(b, off, dst, n); return ICD_OK; }
  if (rc == ICD_OK) rc = b->ops->rd(b, off, dst, n);
  if (rc != ICD_OK) memset(dst, 0xff, n);
  return rc;
}
static inline int icd_wr(icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  int rc = icd_win_check(b, "write", off, n);
  if (rc == ICD_OK && b->ptr) { icd_mapped_wr(b, off, src, n); return ICD_OK; }
  return rc == ICD_OK ? b->ops->wr(b, off, src, n) : rc;
}
static inline int icd_rd32(icd_bar_t *b, uint64_t off, uint32_t *v) { return icd_rd(b, off, v, 4); }
static inline int icd_wr32(icd_bar_t *b, uint64_t off, uint32_t v) { return icd_wr(b, off, &v, 4); }


int icd_rd_issue(icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *t);
int icd_rd_take(icd_bar_t *b, icd_tok_t *t, void *dst, uint32_t len);


int icd_atexit_teardown(icd_dev_t *d, void (*fn)(void *), void *arg);


int icd_crash_install(void);
void icd_crash_uninstall(void);


void icd_null_counts(icd_dev_t *d, unsigned long *resets, unsigned long *fences);
#endif
