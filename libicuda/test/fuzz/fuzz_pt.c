// F9 (docs/audit/C-bringup.md, fuzz plan; with F8's allocator arithmetic): the memory manager and its page tables on a
// fake video memory window, driven by a sequence of operations, each three bytes:
//   0: allocate pages: n % 128 + 1, or with bit 15 set, 1-8 2 MB chunks and 0-15 pages over
//                                            2: allocate a size within 2^20 pages of 2^64 (M1: must refuse, not hang)
//   1: free live allocation n % live         3: allocate n + 1 bytes (not a page multiple)
// Invariants: an allocation covers what was asked, overlaps nothing live, and its first and last pages translate
// through the page tables; after a free neither does; a refusal is the only alternative. Everything live is freed at
// the end of each input, and every input starts from a freshly initialised manager over a zeroed window: page-table
// pages are kept for the device's life by design (pt.c), so without that the tree and the allocators' fragmentation
// carried from input to input, the inputs were not independent, and the 5-minute run's one timeout was that history
// (exec/s fell from 512 to 152 over 23k inputs; the input alone runs in 40 ms).
//
// THROUGHPUT (the second fresh verifier: 4,424 inputs in 60 s). Op 0 used to ask for up to 4096 pages, and an
// allocation is built from 2 MB chunks and then single 4 KB pages for what is left (pt.c, PALLOC_RANGES): up to 511
// separate blocks per allocation, 32 allocations live, and tinynv_tlsf_release (module D's tlsf.c) finds a block by
// walking the whole block list - so one input's frees were quadratic in up to 16k blocks (sampled: 70% of the time in
// that one function). Op 0 now takes a small size, or 2 MB chunks with a small remainder, which still drives both chunk
// sizes and both table levels and holds the 4 KB pieces per allocation to 127.
#include "mmu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WINDOW (16u << 20)    // the boot region and the page-table reservation (VRAM / 512) live in it
#define VRAM (4ull << 30)
#include "tlsf.h"
#define REGS (16u << 20)
static tinynv_dev_t dev;
static tinynv_mm_t mm;
static int bar_info(icd_dev_t *p, int bar, uint64_t *base, uint64_t *size) {
  (void)p; (void)bar;
  if (base) *base = 0;
  if (size) *size = WINDOW;
  return ICD_OK;
}
static const struct icd_dev_ops stub_ops = {.bar_info = bar_info};
static icd_dev_t stub_pci = {.ops = &stub_ops, .name = "fuzz"};
static uint32_t *regs;
static void *window;
static int reg_rd(const icd_bar_t *m, uint64_t off, void *dst, size_t n) {
  (void)m;
  for (size_t i = 0; i < n; i += 4) {
    uint32_t v = regs[(off + i) / 4];
    if (off + i == NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE) v &= ~(1u << 31);
    memcpy((uint8_t *)dst + i, &v, n - i < 4 ? n - i : 4);
  }
  return ICD_OK;
}
static int reg_wr(const icd_bar_t *m, uint64_t off, const void *src, size_t n) {
  (void)m;
  memcpy((uint8_t *)regs + off, src, n);
  return ICD_OK;
}
static const struct icd_bar_ops reg_ops = {.rd = reg_rd, .wr = reg_wr};

int LLVMFuzzerInitialize(int *argc, char ***argv) {
  (void)argc; (void)argv;
  window = calloc(1, WINDOW);
  regs = calloc(1, REGS);
  FUZZ_CHECK(!(!window || !regs));
  stub_pci.gen = atomic_load(&icd_proc_gen);
  stub_pci.owner = getpid();
  stub_pci.timeout_ms = ICD_TIMEOUT_DEFAULT_MS;
  dev.vram = (icd_bar_t){.ptr = window, .size = WINDOW, .index = 1, .flags = ICD_WIN_DEVICE, .dev = &stub_pci};
  dev.mmio = (icd_bar_t){.ptr = NULL, .size = REGS, .index = 0, .flags = ICD_WIN_DEVICE, .dev = &stub_pci, .ops = &reg_ops};
  dev.vram_size = VRAM;
  dev.mmu_ver = 3;
  dev.pci = &stub_pci;
  return 0;
}

static void fresh_mm(void) {
  static int started;
  if (started) {
    tinynv_tlsf_free_all(mm.boot.alloc);
    tinynv_tlsf_free_all(mm.ptable.alloc);
    tinynv_tlsf_free_all(mm.pa.alloc);
    tinynv_tlsf_free_all(mm.va);
  }
  started = 1;
  memset(window, 0, WINDOW);
  FUZZ_CHECK(!tinynv_mm_init(&mm, &dev));
}

static int mapped(uint64_t va) {
  tinynv_pt_walk_t w;
  tinynv_pt_walk_begin(&w, &mm, mm.root_page_table, va, 0);
  uint64_t left = 4096, off = 0;
  tinynv_pt_run_t run;
  return tinynv_pt_walk_next(&w, &left, &off, 0, &run) > 0 && tinynv_pt_valid(&mm, &run.pt, run.idx);
}

#define MAXLIVE 32
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static tinynv_vmap_t live[MAXLIVE];
  uint64_t asked[MAXLIVE];
  int n = 0;
  fresh_mm();
  for (size_t i = 0; i + 3 <= size && i < 3 * 64; i += 3) {
    uint32_t op = data[i] % 4, arg = data[i + 1] | (uint32_t)data[i + 2] << 8;
    if (op == 1) {
      if (!n) continue;
      int k = (int)(arg % (uint32_t)n);
      uint64_t va = live[k].va, sz = live[k].size;
      tinynv_vmap_free(&mm, &live[k]);
      FUZZ_CHECK(!(mapped(va) || mapped(va + sz - 4096)));
      live[k] = live[--n];
      asked[k] = asked[n];
      continue;
    }
    if (n == MAXLIVE) continue;
    uint64_t pages = arg & 0x8000 ? ((uint64_t)(arg >> 8) % 8 + 1) * 512 + arg % 16 : (uint64_t)(arg % 128) + 1;
    uint64_t want = op == 0 ? pages * 4096 : op == 2 ? ~0ull - (uint64_t)arg * 4096 * 16 : (uint64_t)arg + 1;
    tinynv_vmap_t m;
    memset(&m, 0, sizeof m);
    if (tinynv_mm_alloc_buffer(&mm, want, 0, 0, 0, 1, 0, &m)) continue;   // a refusal is allowed
    FUZZ_CHECK(!(op == 2 || m.size < want));   // nothing near 2^64 fits; and what was handed back covers the ask
    for (int k = 0; k < n; k++)
      FUZZ_CHECK(!(!(m.va + m.size <= live[k].va || live[k].va + live[k].size <= m.va)));
    FUZZ_CHECK(!(!mapped(m.va) || !mapped(m.va + m.size - 4096)));
    live[n] = m;
    asked[n++] = want;
  }
  while (n) tinynv_vmap_free(&mm, &live[--n]);
  return 0;
}
