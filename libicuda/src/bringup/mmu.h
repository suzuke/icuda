// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/mmu.h.


#ifndef TINYNV_MMU_H
#define TINYNV_MMU_H
#include "dev.h"
#include "tlsf.h"
#include "fw_layout.h"

#define TINYNV_BAD_ADDR ((uint64_t)-1)


#define TINYNV_MAP_PAGE 0x1000ull

typedef enum { TINYNV_REGION_BOOT, TINYNV_REGION_PTABLE, TINYNV_REGION_VRAM } tinynv_region_kind_t;


typedef struct { const char *name; uint64_t base, size; struct tinynv_tlsf *alloc; } tinynv_region_t;

#define TINYNV_MAX_PT_LEVELS 8

typedef struct {
  tinynv_dev_t *dev;
  tinynv_region_t boot;
  tinynv_region_t ptable;
  tinynv_region_t pa;
  struct tinynv_tlsf *va;
  int reserve_ptable, va_bits, levels;
  uint64_t va_base;


  int wedged;


  uint64_t tables_made;


  uint64_t leaked_bytes, leaked_n;
  unsigned h4_collisions;

  uint64_t pte_covers[TINYNV_MAX_PT_LEVELS];
  uint32_t pte_cnt[TINYNV_MAX_PT_LEVELS];
  uint64_t root_page_table;


  uint64_t bar_pool_base, bar_pool_size, bar_pool_next;

  uint64_t exec_pool_base, exec_pool_size, exec_pool_next;
} tinynv_mm_t;


int tinynv_mm_check_fw_carveout(const tinynv_mm_t *mm, uint64_t wpr2_lo, uint64_t wpr2_hi, char *line, size_t n);


typedef struct { uint64_t paddr; int lv; } tinynv_pt_t;

typedef struct { tinynv_pt_t pt; uint32_t idx; uint64_t covers; } tinynv_pt_frame_t;

typedef struct {
  tinynv_mm_t *mm;
  uint64_t vaddr;
  int create, depth;
  tinynv_pt_frame_t stack[TINYNV_MAX_PT_LEVELS];
} tinynv_pt_walk_t;


typedef struct { tinynv_pt_t pt; uint32_t idx, entries; uint64_t covers, off; } tinynv_pt_run_t;

void tinynv_pt_walk_begin(tinynv_pt_walk_t *c, tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, int create);
int tinynv_pt_walk_next(tinynv_pt_walk_t *c, uint64_t *size, uint64_t *off, uint64_t paddr, tinynv_pt_run_t *out);


#define TINYNV_PTE_SYSMEM   0x1u
#define TINYNV_PTE_UNCACHED 0x2u

void tinynv_pt_set_entry(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx, uint64_t paddr, int table,
                         uint32_t flags, int valid);
int tinynv_pt_is_page(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx);
int tinynv_pt_valid(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx);


int tinynv_mm_page_tables(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size, tinynv_pt_t *out, int *n);

typedef struct { uint64_t paddr, size; } tinynv_paddr_range_t;


typedef struct {
  uint64_t va, size;
  int nranges;
  tinynv_paddr_range_t *ranges;
  int in_bar_pool;
  icd_dma_t dma;
  int in_sysmem;
} tinynv_vmap_t;

void tinynv_vmap_free(tinynv_mm_t *mm, tinynv_vmap_t *m);
int tinynv_mm_unmap_range(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size);


int tinynv_mm_alloc_buffer(tinynv_mm_t *mm, uint64_t size, int host, int cpu_access, int uncached, int force_devmem,
                           int zero, tinynv_vmap_t *out);


int tinynv_mm_reserve_bar_pool(tinynv_mm_t *mm);

int tinynv_mm_reserve_cpu_region(tinynv_mm_t *mm, uint64_t size);

int tinynv_mm_map_range(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size, const tinynv_paddr_range_t *paddrs, int npaddrs,
                        uint32_t flags);
int tinynv_mm_valloc(tinynv_mm_t *mm, uint64_t size, uint64_t align, int contiguous, int uncached, tinynv_vmap_t *out);


typedef struct {
  icd_bar_t view;
  uint64_t paddr;
  uint64_t *addrs;
  size_t naddrs, size;
  icd_dma_t dma;
  int in_sysmem;
} tinynv_bootmem_t;

int tinynv_mm_init(tinynv_mm_t *mm, tinynv_dev_t *dev);


#define TINYNV_MM_SIZE_MAX (1ull << 44)
int tinynv_mm_size_ok(uint64_t size, uint64_t align, const char *what);
uint64_t tinynv_mm_palloc(tinynv_mm_t *mm, uint64_t size, uint64_t align, int zero, tinynv_region_kind_t kind);
uint64_t tinynv_mm_alloc_va(tinynv_mm_t *mm, uint64_t size, uint64_t align);

void tinynv_va_tag_set(const char *tag);
void tinynv_va_ledger_free(uint64_t va, uint64_t size);


void tinynv_va_ledger_free_cleared(uint64_t va, uint64_t size);
void tinynv_va_ledger_describe(uint64_t va);
int tinynv_va_ledger_tag(uint64_t va, char *out, size_t n);


int tinynv_va_ledger_state(uint64_t va, uint64_t mapping_va);


int tinynv_alloc_boot_mem(tinynv_mm_t *mm, size_t size, const void *data, int sysmem, tinynv_bootmem_t *out);
void tinynv_free_boot_mem(tinynv_mm_t *mm, tinynv_bootmem_t *m);

#endif
