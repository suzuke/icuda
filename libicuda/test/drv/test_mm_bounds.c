


#include "mmu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include "tlsf.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define WINDOW (128u << 20)
#define VRAM (32ull << 30)
#define PAGE_SZ 4096
#define REGS (16u << 20)
static tinynv_dev_t dev;
static tinynv_mm_t mm;
static int bar_info(icd_dev_t *p, int bar, uint64_t *base, uint64_t *size) {
  (void)p; (void)bar;
  if (base) *base = 0;
  if (size) *size = WINDOW;
  return ICD_OK;
}
static int dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out) {
  (void)d;
  size_t np = (size + 4095) / 4096;
  out->va = malloc(np * 4096);
  out->pages = calloc(np, sizeof(uint64_t));
  if (!out->va || !out->pages) return ICD_EFULL;
  memset(out->va, 0xaa, np * 4096);
  for (size_t i = 0; i < np; i++) out->pages[i] = 0x80000000ull + i * 4096;
  out->size = np * 4096;
  out->npages = np;
  out->view = (icd_bar_t){.ptr = out->va, .size = out->size};
  return ICD_OK;
}
static int dma_frees;
static void dma_free(icd_dev_t *d, icd_dma_t *dma) { (void)d; free(dma->va); free(dma->pages); dma_frees++; }
static const struct icd_dev_ops stub_ops = {.bar_info = bar_info, .dma_alloc = dma_alloc, .dma_free = dma_free};
static icd_dev_t stub_pci = {.ops = &stub_ops, .name = "test"};
static uint32_t *regs;
static int refuse_inval;
static int reg_rd(const icd_bar_t *m, uint64_t off, void *dst, size_t n) {
  (void)m;
  if (refuse_inval && off == NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE) return ICD_REFUSED;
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

static int mmu_ver = 3;
static int start_up(void) {
  memset(&dev, 0, sizeof dev);
  void *window = calloc(1, WINDOW);
  regs = calloc(1, REGS);
  if (!window || !regs) return -1;
  stub_pci.gen = atomic_load(&icd_proc_gen);
  stub_pci.owner = getpid();
  stub_pci.timeout_ms = ICD_TIMEOUT_DEFAULT_MS;
  dev.vram = (icd_bar_t){.ptr = window, .size = WINDOW, .index = 1, .flags = ICD_WIN_DEVICE, .dev = &stub_pci};
  dev.mmio = (icd_bar_t){.ptr = NULL, .size = REGS, .index = 0, .flags = ICD_WIN_DEVICE, .dev = &stub_pci, .ops = &reg_ops};
  dev.vram_size = VRAM;
  dev.mmu_ver = mmu_ver;
  dev.pci = &stub_pci;
  return tinynv_mm_init(&mm, &dev);
}

static int mapped(uint64_t va) {
  tinynv_pt_walk_t w;
  tinynv_pt_walk_begin(&w, &mm, mm.root_page_table, va, 0);
  uint64_t left = 4096, off = 0;
  tinynv_pt_run_t run;
  return tinynv_pt_walk_next(&w, &left, &off, 0, &run) > 0 && tinynv_pt_valid(&mm, &run.pt, run.idx);
}


static void control(void) {
  tinynv_vmap_t m;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 3 << 20, 0, 0, 0, 1, 0, &m), "a 3 MB buffer was refused: %s", tinynv_last_error());
  CHECK(m.size >= (3u << 20) && mapped(m.va) && mapped(m.va + m.size - 4096), "the 3 MB buffer is not mapped");
  tinynv_vmap_free(&mm, &m);
}

static void buffer_near_2_64(void) {
  uint64_t sizes[] = {~0ull, ~0ull - (1ull << 20), 1ull << 63, TINYNV_MM_SIZE_MAX + 1};
  for (int i = 0; i < 4; i++) {
    tinynv_vmap_t m;
    memset(&m, 0, sizeof m);
    int rc = tinynv_mm_alloc_buffer(&mm, sizes[i], 0, 0, 0, 1, 0, &m);
    CHECK(rc, "a %#llx byte buffer was granted (va %#llx, size %#llx)", (unsigned long long)sizes[i],
          (unsigned long long)m.va, (unsigned long long)m.size);
    if (!rc) tinynv_vmap_free(&mm, &m);
  }
}

static void va_2_63(void) {
  CHECK(tinynv_mm_alloc_va(&mm, 1ull << 63, 0) == TINYNV_BAD_ADDR, "a 2^63 byte address range was granted");
  CHECK(tinynv_mm_alloc_va(&mm, ~0ull, 0) == TINYNV_BAD_ADDR, "a 2^64 - 1 byte address range was granted");
}
static void valloc_near_2_64(void) {
  tinynv_vmap_t m;
  int rc = tinynv_mm_valloc(&mm, ~0ull - 0xfff, 4096, 0, 0, &m);
  CHECK(rc, "a %#llx byte valloc was granted", ~0ull - 0xfff);
  rc = tinynv_mm_valloc(&mm, 1ull << 20, ~0ull, 0, 0, &m);
  CHECK(rc, "a valloc aligned to 2^64 - 1 was granted");
}
static void palloc_wrap(void) {
  CHECK(tinynv_mm_palloc(&mm, ~0ull, 4096, 0, TINYNV_REGION_VRAM) == TINYNV_BAD_ADDR, "a 2^64 - 1 byte physical "
        "allocation was granted");
  CHECK(tinynv_mm_palloc(&mm, ~0ull - 0xffe, 4096, 0, TINYNV_REGION_VRAM) == TINYNV_BAD_ADDR, "a physical allocation "
        "that rounds to 0 was granted");
}


static void fill_window(void) {
  uint64_t top = mm.pa.base;
  while (top < WINDOW) {
    uint64_t p = tinynv_mm_palloc(&mm, 16u << 20, 4096, 0, TINYNV_REGION_VRAM);
    if (p == TINYNV_BAD_ADDR) break;
    top = p + (16u << 20);
  }
}
static void palloc_zero_past_window(void) {
  fill_window();
  uint64_t used = tinynv_tlsf_used(mm.pa.alloc);
  uint64_t p = tinynv_mm_palloc(&mm, 1u << 20, 4096, 1, TINYNV_REGION_VRAM);
  CHECK(p == TINYNV_BAD_ADDR, "a zeroed allocation at %#llx, past the %#x byte window, was granted unzeroed",
        (unsigned long long)p, WINDOW);
  CHECK(tinynv_tlsf_used(mm.pa.alloc) == used, "the refused allocation was not given back (%#llx -> %#llx used)",
        (unsigned long long)used, (unsigned long long)tinynv_tlsf_used(mm.pa.alloc));
}
static void boot_mem_past_window(void) {
  fill_window();
  uint64_t used = tinynv_tlsf_used(mm.pa.alloc);
  tinynv_bootmem_t b;
  static const uint8_t image[64] = {1, 2, 3};
  CHECK(tinynv_alloc_boot_mem(&mm, sizeof image, image, 0, &b), "a boot image past the window was accepted");
  CHECK(tinynv_tlsf_used(mm.pa.alloc) == used, "the refused boot image's video memory was not given back");
}
static void boot_mem_control(void) {
  tinynv_bootmem_t b;
  static const uint8_t image[64] = {1, 2, 3};
  CHECK(!tinynv_alloc_boot_mem(&mm, sizeof image, image, 0, &b), "a boot image inside the window was refused: %s",
        tinynv_last_error());
  CHECK(b.paddr + 4096 <= WINDOW && !memcmp((uint8_t *)dev.vram.ptr + b.paddr, image, sizeof image), "the image is not there");
}
static void buffer_zero_host(void) {
  tinynv_vmap_t m;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 3 * 4096, 1, 1, 0, 0, 1, &m), "a zeroed host buffer was refused: %s", tinynv_last_error());
  int dirty = 0;
  for (size_t i = 0; i < m.dma.size; i++) dirty += ((uint8_t *)m.dma.va)[i] != 0;
  CHECK(!dirty, "a host buffer asked for zeroed has %d non-zero bytes", dirty);
  tinynv_vmap_free(&mm, &m);
}
static void buffer_host_va_refused(void) {
  mm.wedged = 0;
  tinynv_vmap_t m;

  for (uint64_t sz = TINYNV_MM_SIZE_MAX >> 1; sz >= 4096; sz >>= 1)
    while (tinynv_mm_alloc_va(&mm, sz, 4096) != TINYNV_BAD_ADDR) {}
  int before = dma_frees;
  CHECK(tinynv_mm_alloc_buffer(&mm, 4096, 1, 1, 0, 0, 0, &m), "a buffer with no address range left was granted");
  CHECK(dma_frees == before + 1, "the host buffer was not given back (%d frees)", dma_frees - before);
}


static void h4_stale_ours(void) {
  tinynv_vmap_t a, b;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &a), "first buffer: %s", tinynv_last_error());

  tinynv_va_ledger_free(a.va, a.size);
  tinynv_tlsf_release(mm.va, a.va);
  int rc = tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &b);
  CHECK(rc && mm.h4_collisions == 1, "the collision was not counted (rc %d, %u)", rc, mm.h4_collisions);
  CHECK(strstr(tinynv_last_error(), "candidate b") != NULL, "not classified as a stale entry of ours: %s", tinynv_last_error());
}
static void h4_foreign_writer(void) {

  const uint64_t next = 0x1000000000ull;
  tinynv_paddr_range_t r = {.paddr = VRAM - (64ull << 20), .size = 4096};
  CHECK(!tinynv_mm_map_range(&mm, mm.root_page_table, next, 4096, &r, 1, 0), "the foreign entry: %s", tinynv_last_error());
  tinynv_vmap_t b;
  int rc = tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &b);
  CHECK(rc && mm.h4_collisions == 1, "the collision was not counted (rc %d, %u)", rc, mm.h4_collisions);
  CHECK(strstr(tinynv_last_error(), "never made") && strstr(tinynv_last_error(), "carveout"),
        "not classified as a foreign entry into the firmware's memory: %s", tinynv_last_error());
}


static void h4_freed_then_foreign(void) {
  tinynv_vmap_t a, b;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &a), "first buffer: %s", tinynv_last_error());
  uint64_t va = a.va;
  tinynv_vmap_free(&mm, &a);
  tinynv_paddr_range_t r = {.paddr = VRAM - (64ull << 20), .size = 4096};
  CHECK(!tinynv_mm_map_range(&mm, mm.root_page_table, va, 4096, &r, 1, 0), "the foreign entry: %s", tinynv_last_error());
  int rc = tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &b);
  CHECK(rc && mm.h4_collisions == 1, "the collision was not counted (rc %d, %u)", rc, mm.h4_collisions);
  CHECK(!strstr(tinynv_last_error(), "candidate b") && strstr(tinynv_last_error(), "cleared"),
        "an entry written after our own were cleared is blamed on us: %s", tinynv_last_error());
}


static void h4_refused_valloc(void) {
  tinynv_vmap_t big, b;
  CHECK(tinynv_mm_valloc(&mm, 1ull << 40, PAGE_SZ, 0, 0, &big) != 0, "a 1 TB allocation on a 32 GB card was granted");
  const uint64_t next = 0x1000000000ull;
  tinynv_paddr_range_t r = {.paddr = VRAM - (64ull << 20), .size = 4096};
  CHECK(!tinynv_mm_map_range(&mm, mm.root_page_table, next, 4096, &r, 1, 0), "the foreign entry: %s", tinynv_last_error());
  int rc = tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &b);
  CHECK(rc && mm.h4_collisions == 1, "the collision was not counted (rc %d, %u)", rc, mm.h4_collisions);
  CHECK(!strstr(tinynv_last_error(), "twice") && strstr(tinynv_last_error(), "candidate c/d"),
        "a range given back by a refused allocation is still live in the ledger: %s", tinynv_last_error());
}


static int lost_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  (void)b; (void)off; memset(dst, 0xff, n); return ICD_ELOST;
}
static int ones_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  (void)b; (void)off; memset(dst, 0xff, n); return ICD_OK;
}
static int any_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  (void)b; (void)off; (void)src; (void)n; return ICD_OK;
}
static const struct icd_bar_ops lost_ops = {.rd = lost_rd, .wr = any_wr}, ones_ops = {.rd = ones_rd, .wr = any_wr};
static void h4_lost_session(void) {
  icd_latch(&stub_pci, ICD_ST_LOST, "test: the transport went away");
  dev.vram.ptr = NULL;
  dev.vram.ops = &lost_ops;
  tinynv_paddr_range_t r = {.paddr = 0x7000000, .size = 4096};
  int rc = tinynv_mm_map_range(&mm, mm.root_page_table, 0x1000000000ull, 4096, &r, 1, 0);
  CHECK(rc && mm.h4_collisions == 0 && !strstr(tinynv_last_error(), "already mapped") &&
        !strstr(tinynv_last_error(), "candidate"), "a lost session was reported as a collision (rc %d, %u counted): %s",
        rc, mm.h4_collisions, tinynv_last_error());
}


static void h4_all_ones(void) {
  dev.vram.ptr = NULL;
  dev.vram.ops = &ones_ops;
  tinynv_paddr_range_t r = {.paddr = 0x7000000, .size = 4096};
  int rc = tinynv_mm_map_range(&mm, mm.root_page_table, 0x1000000000ull, 4096, &r, 1, 0);
  CHECK(rc && mm.h4_collisions == 0 && icd_state(&stub_pci, NULL, 0) == ICD_ST_LOST &&
        !strstr(tinynv_last_error(), "candidate"), "an all-ones window was reported as a collision (rc %d, %u counted, "
        "state %d): %s", rc, mm.h4_collisions, icd_state(&stub_pci, NULL, 0), tinynv_last_error());
}


static uint8_t *sw_backing;
static long sw_reads, sw_at;
static int sw_mode;
static int sw_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  (void)b;
  long r = sw_reads++;
  if (sw_mode && r >= sw_at) {
    if (sw_mode == 2 && r == sw_at) icd_latch(&stub_pci, ICD_ST_LOST, "test: lost between reads");
    memset(dst, 0xff, n);
    return sw_mode == 2 ? ICD_ELOST : ICD_OK;
  }
  memcpy(dst, sw_backing + off, n);
  return ICD_OK;
}
static int sw_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  (void)b;
  if (sw_mode == 2 && sw_reads > sw_at) return ICD_ELOST;
  memcpy(sw_backing + off, src, n);
  return ICD_OK;
}
static const struct icd_bar_ops sw_ops = {.rd = sw_rd, .wr = sw_wr};


static int sweep_op(int op) {
  if (op == 2) return tinynv_mm_unmap_range(&mm, mm.root_page_table, 0x1000000000ull, 4096);
  tinynv_paddr_range_t r[2] = {{.paddr = 0x7000000, .size = op ? 2u << 20 : 4096}, {.paddr = 0x7400000, .size = 8192}};
  return tinynv_mm_map_range(&mm, mm.root_page_table, op ? 0x1000200000ull : 0x1000000000ull, op ? (2u << 20) + 8192 : 4096,
                             r, op ? 2 : 1, 0);
}
static int sweep_setup(int ver, int op, int premap) {
  atomic_store(&stub_pci.state, 0);
  atomic_store(&stub_pci.claimed, 0);
  free((void *)dev.vram.ptr);
  free(regs);
  mmu_ver = ver;
  sw_mode = 0;
  if (start_up()) return -1;
  sw_backing = (uint8_t *)dev.vram.ptr;
  dev.vram.ptr = NULL;
  dev.vram.ops = &sw_ops;
  tinynv_paddr_range_t r0 = {.paddr = 0x6000000, .size = 4096};
  if (premap && tinynv_mm_map_range(&mm, mm.root_page_table, 0x1000010000ull, 4096, &r0, 1, 0)) return -1;
  tinynv_paddr_range_t r1 = {.paddr = 0x6100000, .size = 4096};
  if (op == 2 && tinynv_mm_map_range(&mm, mm.root_page_table, 0x1000000000ull, 4096, &r1, 1, 0)) return -1;
  return 0;
}
static void sweep_restore(void) {
  sw_mode = 0;
  dev.vram.ptr = sw_backing;
  dev.vram.ops = NULL;
}
static void h4_lost_sweep(void) {
  alarm(120);
  int bad = 0, cases = 0;
  for (int ver = 2; ver <= 3; ver++)
    for (int op = 0; op <= 2; op++)
      for (int premap = 0; premap <= 1; premap++) {
        if (sweep_setup(ver, op, premap)) { CHECK(0, "sweep: set-up: %s", tinynv_last_error()); return; }
        sw_reads = 0;
        int rc0 = sweep_op(op);
        long total = sw_reads;
        sweep_restore();
        if (rc0) { CHECK(0, "sweep: ver %d op %d uncut: %s", ver, op, tinynv_last_error()); return; }
        for (int m = 1; m <= 2; m++)
          for (long k = 0; k <= total; k++) {
            if (sweep_setup(ver, op, premap)) { CHECK(0, "sweep: set-up: %s", tinynv_last_error()); return; }
            unsigned before = mm.h4_collisions;
            sw_reads = 0; sw_at = k; sw_mode = m;
            int rc = sweep_op(op);
            long used = sw_reads;
            sweep_restore();
            cases++;
            const char *msg = rc ? tinynv_last_error() : "";
            int lost = rc && strstr(msg, "lost") && icd_state(&stub_pci, NULL, 0) == ICD_ST_LOST;
            int finished_first = !rc && used <= k;
            if (mm.h4_collisions != before || !(lost || finished_first)) {
              if (bad++ < 5) printf("  sweep ver %d op %d mode %d premap %d read %ld of %ld: rc %d, %u counted: %.160s\n", ver,
                                    op, m, premap, k, total, rc, mm.h4_collisions - before, rc ? msg : "(done)");
            }
          }
      }
  CHECK(!bad, "h4_lost_sweep: %d of %d cases not reported as lost", bad, cases);
  printf("  h4_lost_sweep: %d cases\n", cases);
}


static void m3_corrupt_pde(void) {
  tinynv_vmap_t a;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &a), "buffer: %s", tinynv_last_error());
  tinynv_pt_t lv[TINYNV_MAX_PT_LEVELS];
  int n = 0;
  CHECK(!tinynv_mm_page_tables(&mm, mm.root_page_table, a.va, 4096, lv, &n) && n >= 2, "the table chain (%d)", n);

  uint64_t victim = tinynv_mm_palloc(&mm, 4096, 4096, 0, TINYNV_REGION_VRAM);
  uint8_t *v = (uint8_t *)dev.vram.ptr + victim;
  memset(v, 0x5a, 4096);

  const tinynv_pt_t *parent = &lv[n - 2];
  uint32_t idx = (uint32_t)((a.va / mm.pte_covers[parent->lv]) % mm.pte_cnt[parent->lv]);
  tinynv_pt_set_entry(&mm, parent, idx, victim, 1, 0, 1);
  tinynv_vmap_free(&mm, &a);
  int touched = 0;
  for (int i = 0; i < 4096; i++) touched += v[i] != 0x5a;
  CHECK(!touched, "the unmap followed the corrupted entry and wrote %d bytes into another allocation", touched);
  CHECK(mm.wedged, "the refused unmap did not stop further allocations");
}


static void invalidate_refused(void) {
  tinynv_vmap_t a;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 4096, 0, 0, 0, 1, 0, &a), "buffer: %s", tinynv_last_error());
  refuse_inval = 1;
  double t0 = tinynv_now_s();
  tinynv_vmap_free(&mm, &a);
  double took = tinynv_now_s() - t0;
  CHECK(took < 0.5 && icd_state(&stub_pci, NULL, 0) == ICD_ST_LOST, "the refused acknowledgement was waited on for "
        "%.2f s (session state %d)", took, icd_state(&stub_pci, NULL, 0));
  CHECK(mm.wedged, "a teardown that was not confirmed did not stop further allocations");
}


static void map_unaligned(void) {
  uint8_t *copy = malloc(WINDOW);
  if (!copy) return;
  memcpy(copy, (const void *)dev.vram.ptr, WINDOW);
  tinynv_paddr_range_t r = {.paddr = 0x7000000, .size = 0x800};
  int rc = tinynv_mm_map_range(&mm, mm.root_page_table, 0x1000000800ull, 0x800, &r, 1, 0);
  size_t changed = 0;
  for (size_t i = 0; i < WINDOW; i++) changed += copy[i] != ((uint8_t *)dev.vram.ptr)[i];
  CHECK(rc != 0 && !changed, "an unaligned mapping returned %d and changed %zu bytes of the page tables", rc, changed);
  free(copy);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"map_unaligned", map_unaligned},
    {"invalidate_refused", invalidate_refused},
    {"m3_corrupt_pde", m3_corrupt_pde},
    {"h4_stale_ours", h4_stale_ours}, {"h4_foreign_writer", h4_foreign_writer},
    {"h4_freed_then_foreign", h4_freed_then_foreign}, {"h4_lost_session", h4_lost_session},
    {"h4_all_ones", h4_all_ones}, {"h4_refused_valloc", h4_refused_valloc}, {"h4_lost_sweep", h4_lost_sweep},
    {"palloc_zero_past_window", palloc_zero_past_window}, {"boot_mem_past_window", boot_mem_past_window},
    {"boot_mem_control", boot_mem_control}, {"buffer_zero_host", buffer_zero_host},
    {"buffer_host_va_refused", buffer_host_va_refused},
    {"control", control}, {"buffer_near_2_64", buffer_near_2_64}, {"va_2_63", va_2_63},
    {"valloc_near_2_64", valloc_near_2_64}, {"palloc_wrap", palloc_wrap},
};

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int ncase = (int)(sizeof cases / sizeof *cases), total = 0, failed = 0;
  for (int i = 0; i < ncase; i++) {
    int want = argc < 2;
    for (int a = 1; a < argc; a++) want |= !strcmp(argv[a], cases[i].name);
    if (!want) continue;
    total++;
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      if (start_up()) { printf("  FAIL: %s: the fake card did not start: %s\n", cases[i].name, tinynv_last_error()); _exit(1); }
      cases[i].fn();
      _exit(fails ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) printf("  FAIL: %s: killed by signal %d%s\n", cases[i].name, WTERMSIG(st),
                                WTERMSIG(st) == SIGALRM ? " (a hang)" : "");
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { failed++; printf("  case %s: FAILED\n", cases[i].name); }
  }
  if (failed) { printf("mm_bounds: %d of %d cases failed\n", failed, total); return 1; }
  printf("mm_bounds: all %d cases passed\n", total);
  return 0;
}
