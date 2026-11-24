// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/pt.c.


#include "tinynv_internal.h"
#include "mmu.h"
#include "nv_regs.h"
#include "nv_structs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 0x1000ull
_Static_assert(PAGE == TINYNV_MAP_PAGE, "this file's page size and the one guarantee 3 refuses against "
                                        "have diverged, so a mapping could be aligned for one and not the other");


static uint64_t pte_covers(tinynv_mm_t *mm, int lv) { return mm->pte_covers[lv]; }
static uint32_t pte_count(tinynv_mm_t *mm, int lv) { return mm->pte_cnt[lv]; }


static int is_dual(tinynv_mm_t *mm, int lv) { return lv == mm->levels - 2; }

static uint32_t pte_index(tinynv_mm_t *mm, int lv, uint64_t va) {
  return (uint32_t)((va / pte_covers(mm, lv)) % pte_count(mm, lv));
}

static uint64_t entry_addr(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx) {
  return pt->paddr + (uint64_t)idx * (is_dual(mm, pt->lv) ? 16 : 8);
}


static void entry_read(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx, uint64_t w[2]) {
  uint64_t at = entry_addr(mm, pt, idx);
  w[0] = w[1] = 0;
  if (!is_dual(mm, pt->lv)) nv_rd_block(&mm->dev->vram, at, &w[0], 8);
  else {
    nv_rd_block(&mm->dev->vram, at + 8, &w[1], 8);
    nv_rd_block(&mm->dev->vram, at, &w[0], 8);
  }
  if ((w[0] == UINT64_MAX || w[1] == UINT64_MAX) && mm->dev->pci && !nv_dead(mm->dev->pci))
    icd_latch(mm->dev->pci, ICD_ST_LOST, "a page-table entry (level %d entry %u) read as all ones: video memory is not "
              "answering, so the card or its window is lost", pt->lv, idx);
}


static int pt_lost(tinynv_mm_t *mm) {
  if (!nv_dead(mm->dev->pci)) return 0;
  tinynv_fail_xport(mm->dev->pci, ICD_ELOST, "walking the page tables");
  return 1;
}

static void entry_write(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx, const uint64_t w[2]) {
  uint64_t at = entry_addr(mm, pt, idx);
  nv_wr_block(&mm->dev->vram, at, &w[0], 8);
  if (is_dual(mm, pt->lv)) nv_wr_block(&mm->dev->vram, at + 8, &w[1], 8);
}


int tinynv_pt_is_page(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx) {
  if (pt->lv >= mm->levels - 1) return 1;
  uint64_t w[2];
  entry_read(mm, pt, idx, w);
  return (int)(w[0] & 1);
}

int tinynv_pt_valid(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx) {
  uint64_t w[2];
  entry_read(mm, pt, idx, w);


  if (tinynv_is_faithful() && pt->lv < mm->levels - 1) entry_read(mm, pt, idx, w);
  if (mm->dev->mmu_ver == 2) {
    if (tinynv_pt_is_page(mm, pt, idx)) return (int)NV_GET_E(w, NV_MMU_VER2_PTE, VALID);
    return is_dual(mm, pt->lv) ? NV_GET_E(w, NV_MMU_VER2_DUAL_PDE, APERTURE_SMALL) != 0
                               : NV_GET_E(w, NV_MMU_VER2_PDE, APERTURE) != 0;
  }
  if (tinynv_pt_is_page(mm, pt, idx)) return (int)NV_GET_E(w, NV_MMU_VER3_PTE, VALID);
  return is_dual(mm, pt->lv) ? NV_GET_E(w, NV_MMU_VER3_DUAL_PDE, APERTURE_SMALL) != 0
                             : NV_GET_E(w, NV_MMU_VER3_PDE, APERTURE) != 0;
}

static uint64_t entry_target(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx) {
  uint64_t w[2];
  if (tinynv_is_faithful()) entry_read(mm, pt, idx, w);
  entry_read(mm, pt, idx, w);

  if (mm->dev->mmu_ver == 2) {
    if (is_dual(mm, pt->lv)) return NV_GET_E(w, NV_MMU_VER2_DUAL_PDE, ADDRESS_SMALL_SYS) << 12;
    return NV_GET_E(w, NV_MMU_VER2_PDE, ADDRESS_SYS) << 12;
  }
  if (is_dual(mm, pt->lv)) return NV_GET_E(w, NV_MMU_VER3_DUAL_PDE, ADDRESS_SMALL) << 12;
  return NV_GET_E(w, NV_MMU_VER3_PDE, ADDRESS) << 12;
}


static int supports_huge_page(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint64_t paddr) {
  return pt->lv >= mm->levels - 3 && paddr % pte_covers(mm, pt->lv) == 0;
}

void tinynv_pt_set_entry(tinynv_mm_t *mm, const tinynv_pt_t *pt, uint32_t idx, uint64_t paddr, int table,
                         uint32_t flags, int valid) {
  uint64_t w[2] = {0, 0};


  if (mm->dev->mmu_ver == 2) {
    if (!table) {
      NV_PUT(w, NV_MMU_VER2_PTE, VALID, valid);
      NV_PUT(w, NV_MMU_VER2_PTE, ADDRESS_SYS, paddr >> 12);
      NV_PUT(w, NV_MMU_VER2_PTE, APERTURE, (flags & TINYNV_PTE_SYSMEM) ? 2 : 0);
      NV_PUT(w, NV_MMU_VER2_PTE, KIND, 6);
      NV_PUT(w, NV_MMU_VER2_PTE, VOL, (flags & TINYNV_PTE_UNCACHED) ? 1 : 0);
    } else if (is_dual(mm, pt->lv)) {
      NV_PUT(w, NV_MMU_VER2_DUAL_PDE, IS_PTE, 0);
      NV_PUT(w, NV_MMU_VER2_DUAL_PDE, APERTURE_SMALL, valid ? 1 : 0);
      NV_PUT(w, NV_MMU_VER2_DUAL_PDE, ADDRESS_SMALL_SYS, paddr >> 12);
      NV_PUT(w, NV_MMU_VER2_DUAL_PDE, NO_ATS, 1);
    } else {
      NV_PUT(w, NV_MMU_VER2_PDE, IS_PTE, 0);
      NV_PUT(w, NV_MMU_VER2_PDE, APERTURE, valid ? 1 : 0);
      NV_PUT(w, NV_MMU_VER2_PDE, ADDRESS_SYS, paddr >> 12);
      NV_PUT(w, NV_MMU_VER2_PDE, NO_ATS, 1);
    }
    entry_write(mm, pt, idx, w);
    return;
  }
  if (!table) {
    uint32_t pcf = (flags & TINYNV_PTE_UNCACHED) ? TINYNV_PCF_RW_UNCACHED : TINYNV_PCF_RW_CACHED;
    NV_PUT(w, NV_MMU_VER3_PTE, VALID, valid);
    NV_PUT(w, NV_MMU_VER3_PTE, ADDRESS_SYS, paddr >> 12);
    NV_PUT(w, NV_MMU_VER3_PTE, APERTURE, (flags & TINYNV_PTE_SYSMEM) ? 2 : 0);
    NV_PUT(w, NV_MMU_VER3_PTE, KIND, 6);
    NV_PUT(w, NV_MMU_VER3_PTE, PCF, pcf);
  } else if (is_dual(mm, pt->lv)) {
    NV_PUT(w, NV_MMU_VER3_DUAL_PDE, IS_PTE, 0);
    NV_PUT(w, NV_MMU_VER3_DUAL_PDE, APERTURE_SMALL, valid ? 1 : 0);
    NV_PUT(w, NV_MMU_VER3_DUAL_PDE, ADDRESS_SMALL, paddr >> 12);
    NV_PUT(w, NV_MMU_VER3_DUAL_PDE, PCF_SMALL, 0b10);
  } else {
    NV_PUT(w, NV_MMU_VER3_PDE, IS_PTE, 0);
    NV_PUT(w, NV_MMU_VER3_PDE, APERTURE, valid ? 1 : 0);
    NV_PUT(w, NV_MMU_VER3_PDE, ADDRESS, paddr >> 12);
    NV_PUT(w, NV_MMU_VER3_PDE, PCF, 0b10);
  }
  entry_write(mm, pt, idx, w);
}


void tinynv_pt_walk_begin(tinynv_pt_walk_t *c, tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, int create) {
  memset(c, 0, sizeof(*c));
  c->mm = mm;
  c->vaddr = vaddr - mm->va_base;
  c->create = create;
  c->depth = 1;
  c->stack[0].pt = (tinynv_pt_t){.paddr = root, .lv = 0};
  c->stack[0].idx = pte_index(mm, 0, c->vaddr);
  c->stack[0].covers = pte_covers(mm, 0);
}


static int in_region(const tinynv_region_t *r, uint64_t a) { return r->size >= PAGE && a >= r->base && a - r->base <= r->size - PAGE; }
static int table_page_ok(tinynv_mm_t *mm, uint64_t a) {
  if (a & (PAGE - 1)) return 0;
  return mm->reserve_ptable ? in_region(&mm->ptable, a) : in_region(&mm->pa, a) || in_region(&mm->boot, a);
}


static int level_down(tinynv_pt_walk_t *c) {
  tinynv_mm_t *mm = c->mm;
  tinynv_pt_frame_t *f = &c->stack[c->depth - 1];
  if (c->depth >= (int)(sizeof(c->stack) / sizeof(*c->stack)))
    return tinynv_fail("the page table walk is deeper than %d levels", c->depth);

  int valid = tinynv_pt_valid(mm, &f->pt, f->idx);
  if (pt_lost(mm)) return -1;
  if (!valid) {
    if (!c->create) return tinynv_fail("virtual address %#llx has no page table at level %d",
                                       (unsigned long long)(c->vaddr + mm->va_base), f->pt.lv);


    mm->tables_made++;
    uint64_t child = tinynv_mm_palloc(mm, PAGE, PAGE, 1, TINYNV_REGION_PTABLE);
    if (child == TINYNV_BAD_ADDR) return -1;
    tinynv_pt_set_entry(mm, &f->pt, f->idx, child, 1, 0, 1);
    if (pt_lost(mm)) return -1;
  }
  int page = tinynv_pt_is_page(mm, &f->pt, f->idx);
  if (pt_lost(mm)) return -1;
  if (page) return tinynv_fail("level %d entry %u is a page where a table was needed", f->pt.lv, f->idx);

  int lv = f->pt.lv + 1;


  uint64_t child = entry_target(mm, &f->pt, f->idx);
  if (pt_lost(mm)) return -1;
  if (!table_page_ok(mm, child))
    return tinynv_fail("AUDIT C-M3: level %d entry %u points at %#llx, which is not a page in this driver's page-table "
                       "region: a corrupted or foreign entry, not followed", f->pt.lv, f->idx, (unsigned long long)child);
  tinynv_pt_frame_t *n = &c->stack[c->depth++];
  n->pt = (tinynv_pt_t){.paddr = child, .lv = lv};
  n->idx = pte_index(mm, lv, c->vaddr);
  n->covers = pte_covers(mm, lv);
  return 0;
}


static void level_up(tinynv_pt_walk_t *c) {
  while (c->depth > 1 && c->stack[c->depth - 1].idx == pte_count(c->mm, c->stack[c->depth - 1].pt.lv)) {
    c->depth--;
    c->stack[c->depth - 1].idx++;
  }
}


int tinynv_pt_walk_next(tinynv_pt_walk_t *c, uint64_t *size, uint64_t *off, uint64_t paddr, tinynv_pt_run_t *out) {
  tinynv_mm_t *mm = c->mm;
  if (!*size) return 0;

  tinynv_pt_frame_t *f = &c->stack[c->depth - 1];
  if (c->create) {

    while (f->covers > *size || !supports_huge_page(mm, &f->pt, paddr + *off) || (c->vaddr & (f->covers - 1)) != 0) {
      if (level_down(c)) return -1;
      f = &c->stack[c->depth - 1];
    }
  } else {

    for (;;) {
      int page = tinynv_pt_is_page(mm, &f->pt, f->idx);
      if (pt_lost(mm)) return -1;
      if (page) break;
      int valid = tinynv_pt_valid(mm, &f->pt, f->idx);
      if (pt_lost(mm)) return -1;
      if (!valid) break;
      if (level_down(c)) return -1;
      f = &c->stack[c->depth - 1];
    }
  }

  uint64_t want = *size / f->covers, room = pte_count(mm, f->pt.lv) - f->idx;
  uint32_t entries = (uint32_t)(want < room ? want : room);

  if (!entries && !c->create) entries = 1;
  if (!entries) return tinynv_fail("a page table level covering %#llx cannot describe %#llx bytes",
                                   (unsigned long long)f->covers, (unsigned long long)*size);

  *out = (tinynv_pt_run_t){.pt = f->pt, .idx = f->idx, .entries = entries, .covers = f->covers, .off = *off};


  uint64_t step = (uint64_t)entries * f->covers;
  *size = step >= *size ? 0 : *size - step;
  *off += step;
  c->vaddr += step;
  f->idx += entries;
  level_up(c);
  return 1;
}


int tinynv_mm_page_tables(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size, tinynv_pt_t *out, int *n) {
  tinynv_pt_walk_t c;
  tinynv_pt_walk_begin(&c, mm, root, vaddr, 1);
  tinynv_pt_run_t run;
  uint64_t left = size, off = 0;
  int rc = tinynv_pt_walk_next(&c, &left, &off, 0, &run);
  if (rc < 0) return -1;
  if (!rc) return tinynv_fail("a zero sized range has no page tables");
  for (int i = 0; i < c.depth; i++) out[i] = c.stack[i].pt;
  *n = c.depth;
  return 0;
}


static int clash_lv = -1, clash_idx = -1;
static uint64_t clash_entry;

static int range_is_mapped(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size, uint64_t *where) {
  tinynv_pt_walk_t look;
  tinynv_pt_walk_begin(&look, mm, root, vaddr, 0);
  uint64_t left = size, off = 0;
  tinynv_pt_run_t run;
  int rc;
  while ((rc = tinynv_pt_walk_next(&look, &left, &off, 0, &run)) > 0)
    for (uint32_t e = 0; e < run.entries; e++) {


      int valid = tinynv_pt_valid(mm, &run.pt, run.idx + e);
      if (pt_lost(mm)) return -1;
      if (!valid) continue;
      uint64_t at = vaddr + run.off + (uint64_t)e * run.covers;
      int page = tinynv_pt_is_page(mm, &run.pt, run.idx + e);
      if (pt_lost(mm)) return -1;
      if (page) {
        if (where) *where = at;
        uint64_t w[2] = {0, 0};
        entry_read(mm, &run.pt, run.idx + e, w);
        if (pt_lost(mm)) return -1;
        clash_lv = run.pt.lv; clash_idx = (int)(run.idx + e); clash_entry = w[0];
        return 1;
      }


      uint64_t sub = run.covers < size ? run.covers : size;
      int deeper = range_is_mapped(mm, root, at, sub, where);
      if (deeper) return deeper;
    }
  return rc < 0 ? -1 : 0;
}


static void h4_classify(tinynv_mm_t *mm, uint64_t mapping_va, uint64_t va, uint64_t entry, char *out, size_t n) {
  int st = tinynv_va_ledger_state(va, mapping_va);
  uint64_t w[2] = {entry, 0};
  uint64_t aperture, target;
  if (mm->dev->mmu_ver == 2) {
    aperture = NV_GET_E(w, NV_MMU_VER2_PTE, APERTURE);
    target = NV_GET_E(w, NV_MMU_VER2_PTE, ADDRESS_VID) << 12;
  } else {
    aperture = NV_GET_E(w, NV_MMU_VER3_PTE, APERTURE);
    target = NV_GET_E(w, NV_MMU_VER3_PTE, ADDRESS_VID) << 12;
  }
  const uint64_t managed_top = mm->pa.base + mm->pa.size;
  const char *where = aperture != 0 ? "a host memory (or peer) page"
                      : target >= managed_top ? "video memory at or above the top of the managed range, the firmware's carveout"
                                              : "video memory inside the range this driver manages";
  snprintf(out, n, "%s; the entry points at %s (%#llx)",
           st == 2 ? "the VA allocator handed this address out twice (live in the ledger)"
           : st == 1 ? "candidate b: a range this driver mapped and freed without confirming its entries were cleared"
           : st == 3 ? "candidate c/d: an entry written after this driver's own were cleared (the range was unmapped, "
                       "invalidated and freed)"
                     : "candidate c/d: an entry this driver never made (not in the VA ledger)",
           where, (unsigned long long)target);
}


static int mmu_invalidate(tinynv_mm_t *mm, uint64_t root) {


  uint32_t fence = nv_rd32(&mm->dev->vram, root);
  if (fence == UINT32_MAX && mm->dev->pci && !nv_dead(mm->dev->pci))
    icd_latch(mm->dev->pci, ICD_ST_LOST, "the page-table root read as all ones while fencing an mmu invalidate: video "
              "memory is not answering, so the card or its window is lost");
  if (pt_lost(mm)) return -1;
  tinynv_wr32(mm->dev, NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE,
              (1u << 0) | (1u << 1) | (1u << 6) | (1u << 31));


  double deadline = tinynv_now_s() + 1.0;
  for (;;) {
    uint32_t v = tinynv_rd32(mm->dev, NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE);

    if (nv_dead(mm->dev->pci)) return tinynv_fail_xport(mm->dev->pci, ICD_ELOST, "waiting for the mmu invalidate");
    if (!(v & (1u << 31))) return 0;
    if (tinynv_now_s() > deadline)
      return tinynv_fail("the mmu did not finish invalidating within a second; a page freed now could still be written "
                         "by the engine");
  }
}

int tinynv_mm_map_range(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size, const tinynv_paddr_range_t *paddrs, int npaddrs,
                        uint32_t flags) {


  if ((vaddr | size) & (PAGE - 1))
    return tinynv_fail("mapping %#llx+%#llx: not page aligned", (unsigned long long)vaddr, (unsigned long long)size);
  for (int i = 0; i < npaddrs; i++)
    if ((paddrs[i].paddr | paddrs[i].size) & (PAGE - 1))
      return tinynv_fail("mapping %#llx+%#llx: physical range %d (%#llx+%#llx) is not page aligned", (unsigned long long)vaddr,
                         (unsigned long long)size, i, (unsigned long long)paddrs[i].paddr, (unsigned long long)paddrs[i].size);
  uint64_t total = 0;
  for (int i = 0; i < npaddrs; i++) total += paddrs[i].size;
  if (total != size) return tinynv_fail("mapping %#llx bytes from ranges totalling %#llx", (unsigned long long)size,
                                        (unsigned long long)total);

  uint64_t clash = 0;
  int busy = range_is_mapped(mm, root, vaddr, size, &clash);
  if (busy < 0) return -1;
  if (busy && nv_dead(mm->dev->pci))
    return tinynv_fail_xport(mm->dev->pci, ICD_ELOST, "reading the page tables before a mapping");
  if (busy) {
    char why[384];
    h4_classify(mm, vaddr, clash, clash_entry, why, sizeof why);
    mm->h4_collisions++;
    fprintf(stderr, "tinynv: AUDIT C-H4 collision #%u: mapping %#llx+%#llx found %#llx already mapped (level %d entry %d = "
                    "%#llx): %s\n", mm->h4_collisions, (unsigned long long)vaddr, (unsigned long long)size,
            (unsigned long long)clash, clash_lv, clash_idx, (unsigned long long)clash_entry, why);
    tinynv_va_ledger_describe(clash);
    return tinynv_fail("mapping %#llx+%#llx: %#llx is already mapped by level %d entry %d = %#llx (of %d levels): %s",
                       (unsigned long long)vaddr, (unsigned long long)size, (unsigned long long)clash,
                       clash_lv, clash_idx, (unsigned long long)clash_entry, mm->levels, why);
  }
  int rc;
  tinynv_pt_run_t run;
  uint64_t left, off;

  tinynv_pt_walk_t build;
  tinynv_pt_walk_begin(&build, mm, root, vaddr, 1);
  for (int i = 0; i < npaddrs; i++) {
    left = paddrs[i].size;
    off = 0;
    while ((rc = tinynv_pt_walk_next(&build, &left, &off, paddrs[i].paddr, &run)) > 0)
      for (uint32_t e = 0; e < run.entries; e++)
        tinynv_pt_set_entry(mm, &run.pt, run.idx + e, paddrs[i].paddr + run.off + (uint64_t)e * run.covers, 0,
                            flags, 1);
    if (rc < 0 || pt_lost(mm)) return -1;
  }


  tinynv_wr32(mm->dev, NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE, (1u << 0) | (1u << 1) | (1u << 6) | (1u << 31));
  return 0;
}


int tinynv_mm_unmap_range(tinynv_mm_t *mm, uint64_t root, uint64_t vaddr, uint64_t size) {
  tinynv_pt_walk_t w;
  tinynv_pt_walk_begin(&w, mm, root, vaddr, 0);
  uint64_t left = size, off = 0;
  tinynv_pt_run_t run;
  int rc;
  while ((rc = tinynv_pt_walk_next(&w, &left, &off, 0, &run)) > 0)
    for (uint32_t e = 0; e < run.entries; e++) tinynv_pt_set_entry(mm, &run.pt, run.idx + e, 0, 0, 0, 0);
  if (rc < 0 || pt_lost(mm)) return -1;
  return mmu_invalidate(mm, root);
}


static tinynv_region_t *region_of(tinynv_mm_t *mm, uint64_t paddr) {
  tinynv_region_t *r[3] = {&mm->boot, &mm->ptable, &mm->pa};
  for (int i = 0; i < 3; i++)
    if (r[i]->alloc && paddr >= r[i]->base && paddr < r[i]->base + r[i]->size) return r[i];
  return NULL;
}


void tinynv_vmap_free(tinynv_mm_t *mm, tinynv_vmap_t *m) {
  if (!m->size) { free(m->ranges); memset(m, 0, sizeof(*m)); return; }


  if (tinynv_mm_unmap_range(mm, mm->root_page_table, m->va, m->size)) {
    mm->wedged = 1;
    mm->leaked_bytes += m->size;
    mm->leaked_n++;
    tinynv_fail("the mapping at %#llx could not be torn down, so its %#llx bytes are being LEAKED rather than reused - "
                "returning them would hand out memory the gpu may still reach through a translation nobody confirmed "
                "was gone. every allocation after this is refused (%llu bytes leaked in %llu mappings so far)",
                (unsigned long long)m->va, (unsigned long long)m->size, (unsigned long long)mm->leaked_bytes,
                (unsigned long long)mm->leaked_n);
    free(m->ranges);
    memset(m, 0, sizeof(*m));
    return;
  }
  tinynv_va_ledger_free_cleared(m->va, m->size);
  tinynv_tlsf_release(mm->va, m->va);

  if (m->in_sysmem) icd_dma_free(mm->dev->pci, &m->dma);
  else if (!m->in_bar_pool)


    for (int i = 0; i < m->nranges; i++) {
      tinynv_region_t *r = region_of(mm, m->ranges[i].paddr);
      if (r) tinynv_tlsf_release(r->alloc, m->ranges[i].paddr);
    }

  free(m->ranges);
  memset(m, 0, sizeof(*m));
}


static const uint64_t PALLOC_RANGES[] = {512ull << 20, 2ull << 20, 4ull << 10};
#define NPALLOC_RANGES (sizeof(PALLOC_RANGES) / sizeof(*PALLOC_RANGES))


static void valloc_unwind(tinynv_mm_t *mm, tinynv_vmap_t *out) {
  for (int i = 0; i < out->nranges; i++) {
    tinynv_region_t *r = region_of(mm, out->ranges[i].paddr);
    if (r) tinynv_tlsf_release(r->alloc, out->ranges[i].paddr);
  }
  if (out->size) {


    tinynv_va_ledger_free_cleared(out->va, out->size);
    tinynv_tlsf_release(mm->va, out->va);
  }
  free(out->ranges);
  memset(out, 0, sizeof(*out));
}


int tinynv_mm_valloc(tinynv_mm_t *mm, uint64_t size, uint64_t align, int contiguous, int uncached, tinynv_vmap_t *out) {
  memset(out, 0, sizeof(*out));
  if (tinynv_mm_size_ok(size, align, "allocation")) return -1;
  size = (size + PAGE - 1) / PAGE * PAGE;
  uint64_t va = tinynv_mm_alloc_va(mm, size, align);
  if (va == TINYNV_BAD_ADDR) return -1;
  out->va = va;
  out->size = size;

  if (contiguous) {
    uint64_t paddr = tinynv_mm_palloc(mm, size, PAGE, 1, TINYNV_REGION_VRAM);
    if (paddr == TINYNV_BAD_ADDR) return valloc_unwind(mm, out), -1;
    if (!(out->ranges = calloc(1, sizeof(*out->ranges)))) {
      tinynv_region_t *r = region_of(mm, paddr);
      if (r) tinynv_tlsf_release(r->alloc, paddr);
      valloc_unwind(mm, out);
      return tinynv_fail("out of memory for an allocation's ranges");
    }
    out->nranges = 1;
    out->ranges[0] = (tinynv_paddr_range_t){.paddr = paddr, .size = size};
    return tinynv_mm_map_range(mm, mm->root_page_table, va, size, out->ranges, 1, uncached ? TINYNV_PTE_UNCACHED : 0);
  }

  size_t cap = 16;
  if (!(out->ranges = calloc(cap, sizeof(*out->ranges)))) return valloc_unwind(mm, out), tinynv_fail("out of memory for an allocation's ranges");
  uint64_t left = size;
  size_t which = 0;
  while (left) {
    while (which < NPALLOC_RANGES && PALLOC_RANGES[which] > left) which++;
    if (which == NPALLOC_RANGES) {


      unsigned long long got = (unsigned long long)(size - left);
      valloc_unwind(mm, out);
      return tinynv_fail("out of video memory: %#llx of the %#llx bytes asked for were found, %#llx short (all of it "
                         "given back)", got, (unsigned long long)size, (unsigned long long)left);
    }
    uint64_t chunk = PALLOC_RANGES[which];
    uint64_t paddr = tinynv_mm_palloc(mm, chunk, chunk, 0, TINYNV_REGION_VRAM);
    if (paddr == TINYNV_BAD_ADDR) { which++; continue; }
    if ((size_t)out->nranges == cap) {
      tinynv_paddr_range_t *bigger = realloc(out->ranges, (cap * 2) * sizeof(*out->ranges));
      if (!bigger) {
        tinynv_region_t *r = region_of(mm, paddr);
        if (r) tinynv_tlsf_release(r->alloc, paddr);
        valloc_unwind(mm, out);
        return tinynv_fail("out of memory for an allocation's ranges");
      }
      out->ranges = bigger;
      cap *= 2;
    }
    out->ranges[out->nranges++] = (tinynv_paddr_range_t){.paddr = paddr, .size = chunk};
    left -= chunk;
  }
  return tinynv_mm_map_range(mm, mm->root_page_table, va, size, out->ranges, out->nranges, uncached ? TINYNV_PTE_UNCACHED : 0);
}

static uint64_t round_up_u(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

int tinynv_mm_alloc_buffer(tinynv_mm_t *mm, uint64_t size, int host, int cpu_access, int uncached, int force_devmem,
                           int zero, tinynv_vmap_t *out) {


  memset(out, 0, sizeof(*out));

  if (tinynv_mm_size_ok(size, 0, "buffer")) return -1;


  int small_window = 0;
  if (!host) {
    uint64_t bar_size = 0;
    if (tinynv_bar_info(mm->dev->pci, 1, NULL, &bar_size)) return -1;
    small_window = bar_size < mm->dev->vram_size;
  }
  if (!host && !force_devmem && (small_window ? cpu_access : (uncached && cpu_access))) host = 1;


  if (zero && !host)
    return tinynv_fail("zeroed video memory is not provided by alloc_buffer (only host memory is zeroed here)");
  if (host) {
    size = round_up_u(size, PAGE);


    int rc = icd_dma_alloc(mm->dev->pci, size, &out->dma);
    if (rc != ICD_OK) return tinynv_fail_xport(mm->dev->pci, rc, "allocating host memory for a buffer");
    if (zero && out->dma.va) memset(out->dma.va, 0, out->dma.size);
    if (out->dma.npages * PAGE > size) size = out->dma.npages * PAGE;

    uint64_t va = tinynv_mm_alloc_va(mm, size, PAGE);
    if (va == TINYNV_BAD_ADDR) { icd_dma_free(mm->dev->pci, &out->dma); memset(out, 0, sizeof(*out)); return -1; }
    out->in_sysmem = 1;
    out->va = va;
    out->size = size;
    out->nranges = (int)out->dma.npages;
    if (!(out->ranges = calloc(out->dma.npages ? out->dma.npages : 1, sizeof(*out->ranges)))) {
      tinynv_va_ledger_free_cleared(va, size);
      tinynv_tlsf_release(mm->va, va);
      icd_dma_free(mm->dev->pci, &out->dma);
      memset(out, 0, sizeof(*out));
      return tinynv_fail("out of memory for an allocation's ranges");
    }

    for (size_t i = 0; i < out->dma.npages; i++)
      out->ranges[i] = (tinynv_paddr_range_t){.paddr = out->dma.pages[i], .size = PAGE};
    return tinynv_mm_map_range(mm, mm->root_page_table, va, size, out->ranges, out->nranges, TINYNV_PTE_SYSMEM | TINYNV_PTE_UNCACHED);
  }


  size = round_up_u(size, size >= (8ull << 20) ? (2ull << 20) : PAGE);


  if (cpu_access && force_devmem && (mm->exec_pool_size || mm->bar_pool_size)) {
    size = round_up_u(size, PAGE);
    uint64_t *next = NULL;
    if (mm->exec_pool_size && round_up_u(mm->exec_pool_next, PAGE) + size <= mm->exec_pool_base + mm->exec_pool_size)
      next = &mm->exec_pool_next;
    else if (mm->bar_pool_size && round_up_u(mm->bar_pool_next, PAGE) + size <= mm->bar_pool_base + mm->bar_pool_size)
      next = &mm->bar_pool_next;
    if (!next)
      return tinynv_fail("neither processor visible reserve has room for %#llx bytes (boot reserve %#llx, later "
                         "reserve %#llx)", (unsigned long long)size, (unsigned long long)mm->bar_pool_size,
                         (unsigned long long)mm->exec_pool_size);
    uint64_t paddr = round_up_u(*next, PAGE);
    *next = paddr + size;

    uint64_t va = tinynv_mm_alloc_va(mm, size, PAGE);
    if (va == TINYNV_BAD_ADDR) return -1;
    if (!(out->ranges = calloc(1, sizeof(*out->ranges)))) return tinynv_fail("out of memory for an allocation's ranges");
    out->va = va;
    out->size = size;
    out->nranges = 1;
    out->in_bar_pool = 1;
    out->ranges[0] = (tinynv_paddr_range_t){.paddr = paddr, .size = size};
    return tinynv_mm_map_range(mm, mm->root_page_table, va, size, out->ranges, 1, uncached ? TINYNV_PTE_UNCACHED : 0);
  }
  return tinynv_mm_valloc(mm, round_up_u(size, PAGE), PAGE, cpu_access, uncached, out);
}
