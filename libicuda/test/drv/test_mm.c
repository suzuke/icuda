// Ported from macuda 4dfe821 cuda-shim/libtinynv/test/test_mm.c (phase 1b skeleton; libicuda/docs/port-status.md).


#include "mmu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
#include "gsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)


#define WINDOW (128u << 20)
#define VRAM (32ull << 30)
#define REGS (16u << 20)

static tinynv_dev_t dev;
static tinynv_mm_t mm;


static int stub_bar_info(icd_dev_t *p, int bar, uint64_t *base, uint64_t *size) {
  (void)p; (void)bar;
  if (base) *base = 0;
  if (size) *size = WINDOW;
  return ICD_OK;
}
static const struct icd_dev_ops stub_ops = {.bar_info = stub_bar_info};
static icd_dev_t stub_pci = {.ops = &stub_ops, .name = "test"};


static uint32_t stub_regs[REGS / 4];
static int stub_rd(const icd_bar_t *m, uint64_t off, void *dst, size_t n) {
  (void)m;
  for (size_t i = 0; i < n; i += 4) {
    uint32_t v = stub_regs[(off + i) / 4];
    if (off + i == NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE) v &= ~(1u << 31);
    memcpy((uint8_t *)dst + i, &v, n - i < 4 ? n - i : 4);
  }
  return ICD_OK;
}
static int stub_wr(const icd_bar_t *m, uint64_t off, const void *src, size_t n) {
  (void)m;
  memcpy((uint8_t *)stub_regs + off, src, n);
  return ICD_OK;
}
static const struct icd_bar_ops stub_win_ops = {.rd = stub_rd, .wr = stub_wr};

static int start_up(void) {
  memset(&dev, 0, sizeof(dev));
  void *window = calloc(1, WINDOW);
  if (!window) { printf("  cannot allocate a %u MB window\n", WINDOW >> 20); return -1; }
  stub_pci.gen = atomic_load(&icd_proc_gen);
  stub_pci.owner = getpid();
  stub_pci.timeout_ms = ICD_TIMEOUT_DEFAULT_MS;
  dev.vram = (icd_bar_t){.ptr = window, .size = WINDOW, .index = 1, .flags = ICD_WIN_DEVICE, .dev = &stub_pci};


  dev.mmio = (icd_bar_t){.ptr = NULL, .size = REGS, .index = 0, .flags = ICD_WIN_DEVICE, .dev = &stub_pci, .ops = &stub_win_ops};
  dev.vram_size = VRAM;
  dev.large_bar = 0;


  {
    const char *v = getenv("TINYNV_TEST_MMU_VER");
    dev.mmu_ver = (v && *v == '2') ? 2 : 3;
  }
  dev.pci = &stub_pci;
  return tinynv_mm_init(&mm, &dev);
}


#define MAX_LIVE 64
static tinynv_vmap_t live[MAX_LIVE];
static uint64_t asked[MAX_LIVE];
static int nlive;

static int still_mapped(uint64_t vaddr, uint64_t size);

static int take(uint64_t bytes) {
  if (nlive == MAX_LIVE) return -1;
  if (tinynv_mm_alloc_buffer(&mm, bytes, 0, 0, 0, 1, 0, &live[nlive])) {
    printf("  FAIL: allocating %#llx bytes: %s\n", (unsigned long long)bytes, tinynv_last_error());

    printf("  mapped spans in the low 2 GB of the address space:\n");
    uint64_t base = 0x1000000000ull, span_from = 0;
    for (uint64_t at = base; at <= base + (2ull << 30); at += 4096) {
      int m = at < base + (2ull << 30) ? still_mapped(at, 4096) : 0;
      if (m && !span_from) span_from = at;
      else if (!m && span_from) {
        printf("    %#14llx .. %#14llx  (%#llx)\n", (unsigned long long)span_from, (unsigned long long)at,
               (unsigned long long)(at - span_from));
        span_from = 0;
      }
    }
    printf("  live at that moment (%d):\n", nlive);
    for (int i = 0; i < nlive; i++)
      printf("    %#14llx + %#9llx (asked %#llx)\n", (unsigned long long)live[i].va,
             (unsigned long long)live[i].size, (unsigned long long)asked[i]);
    fails++;
    return -1;
  }
  asked[nlive] = bytes;

  CHECK(live[nlive].size >= bytes, "asked for %#llx and got a %#llx byte range", (unsigned long long)bytes,
        (unsigned long long)live[nlive].size);
  for (int i = 0; i < nlive; i++) {
    uint64_t a0 = live[i].va, a1 = a0 + live[i].size, b0 = live[nlive].va, b1 = b0 + live[nlive].size;
    CHECK(b1 <= a0 || a1 <= b0, "%#llx+%#llx overlaps %#llx+%#llx", (unsigned long long)b0,
          (unsigned long long)live[nlive].size, (unsigned long long)a0, (unsigned long long)live[i].size);
  }
  return nlive++;
}


static int still_mapped(uint64_t vaddr, uint64_t size) {
  int found = 0;
  for (uint64_t at = vaddr; at < vaddr + size; at += 4096) {
    tinynv_pt_walk_t w;
    tinynv_pt_walk_begin(&w, &mm, mm.root_page_table, at, 0);
    uint64_t left = 4096, off = 0;
    tinynv_pt_run_t run;
    if (tinynv_pt_walk_next(&w, &left, &off, 0, &run) > 0 && tinynv_pt_valid(&mm, &run.pt, run.idx))
      found++;
  }
  return found;
}

static void give_back(int i) {
  if (i < 0 || i >= nlive) return;
  uint64_t va = live[i].va, size = live[i].size;
  tinynv_vmap_free(&mm, &live[i]);
  int left = still_mapped(va, size);
  CHECK(!left, "after freeing %#llx+%#llx, %d of its %llu pages are still mapped", (unsigned long long)va,
        (unsigned long long)size, left, (unsigned long long)(size / 4096));
  live[i] = live[--nlive];
  asked[i] = asked[nlive];
}


static int replay(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) { printf("  cannot open %s\n", path); return 1; }
  char line[512];
  long mallocs = 0, frees = 0, launches = 0, unmatched = 0;


  static const uint64_t slm[] = {162ull << 20, 200ull << 20, 244ull << 20};
  size_t grown = 0;
  tinynv_vmap_t local = {0};

  while (fgets(line, sizeof(line), f)) {
    if (line[0] == '#') continue;
    unsigned long long bytes = 0;
    if (sscanf(line, "MALLOC %llu", &bytes) == 1) {
      if (take(bytes) < 0) { fclose(f); return 1; }
      mallocs++;
    } else if (sscanf(line, "FREE %llu", &bytes) == 1) {
      int at = -1;
      for (int i = nlive - 1; i >= 0; i--) if (asked[i] == bytes) { at = i; break; }
      if (at < 0) unmatched++; else give_back(at);
      frees++;
    } else if (!strncmp(line, "LAUNCH", 6)) {
      launches++;

      if (grown < sizeof(slm) / sizeof(*slm) && launches % 640 == 1) {
        tinynv_vmap_t next;
        if (tinynv_mm_alloc_buffer(&mm, slm[grown], 0, 0, 0, 1, 0, &next)) {
          printf("  FAIL: growing local memory to %llu MB: %s\n", (unsigned long long)(slm[grown] >> 20),
                 tinynv_last_error());
          fails++;
          fclose(f);
          return 1;
        }
        uint64_t lva = local.va, lsz = local.size;
        tinynv_vmap_free(&mm, &local);
        if (lsz) {
          int leftover = still_mapped(lva, lsz);
          CHECK(!leftover, "after freeing local memory %#llx+%#llx, %d of its %llu pages are still mapped",
                (unsigned long long)lva, (unsigned long long)lsz, leftover, (unsigned long long)(lsz / 4096));
        }
        local = next;
        grown++;
      }
    }
    if (fails) { printf("  stopped after %ld mallocs, %ld frees, %ld launches\n", mallocs, frees, launches); break; }
  }
  fclose(f);
  tinynv_vmap_free(&mm, &local);
  printf("  replayed %ld mallocs, %ld frees, %ld launches, %zu local-memory growths; %ld frees matched nothing live\n",
         mallocs, frees, launches, grown, unmatched);
  while (nlive) give_back(0);
  return fails ? 1 : 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (start_up()) { printf("  %s\n", tinynv_last_error()); return 1; }
  if (argc > 1) {
    printf("replaying %s\n", argv[1]);
    int rc = replay(argv[1]);
    printf(fails ? "%d checks failed\n" : "all checks passed\n", fails);
    return rc;
  }
  printf("video memory %llu GB, page tables reserved at %#llx, root table at %#llx\n",
         (unsigned long long)(VRAM >> 30), (unsigned long long)mm.ptable.base, (unsigned long long)mm.root_page_table);


  CHECK(mm.pa.base == 0x4200000ull, "the video-memory region starts at %#llx, not 0x4200000: the reservation moved the "
        "page-table size and every recorded address with it", (unsigned long long)mm.pa.base);
  CHECK(mm.pa.base + mm.pa.size == VRAM - TINYNV_FW_RESERVE_TOP, "the manager stops at %#llx, not %llu MB under the "
        "top", (unsigned long long)(mm.pa.base + mm.pa.size), (unsigned long long)(TINYNV_FW_RESERVE_TOP >> 20));


  {
    const uint64_t M = 1ull << 20, V = VRAM, top = mm.pa.base + mm.pa.size;
    char line[256];
    CHECK(tinynv_mm_check_fw_carveout(&mm, V - 225 * M, V - 22 * M, line, sizeof line) == 0,
          "a 203 MB wpr2 starting 225 MB below the top was refused: %s", tinynv_last_error());
    CHECK(strstr(line, "the manager stops") != NULL, "the sound case did not describe itself: %s", line);
    CHECK(tinynv_mm_check_fw_carveout(&mm, V - 300 * M, V - 97 * M, line, sizeof line) != 0,
          "a wpr2 starting 300 MB below the top - 44 MB inside the manager - was accepted");
    CHECK(strstr(tinynv_last_error(), "raise TINYNV_FW_RESERVE_TOP") != NULL,
          "the refusal does not say what to do about it: %s", tinynv_last_error());
    CHECK(tinynv_mm_check_fw_carveout(&mm, 0, 0, line, sizeof line) == 0 && strstr(line, "unverified") != NULL,
          "hidden registers (0, 0) should read as unverified, not as a refusal or a pass: %s", line);
    CHECK(tinynv_mm_check_fw_carveout(&mm, V - 30 * M, V - 25 * M, line, sizeof line) != 0, "a 5 MB 'wpr2' was believed");
    CHECK(tinynv_mm_check_fw_carveout(&mm, V - 900 * M, V, line, sizeof line) != 0, "a 900 MB 'wpr2' was believed");
    CHECK(tinynv_mm_check_fw_carveout(&mm, V - 225 * M, V + 10 * M, line, sizeof line) != 0,
          "a wpr2 past the end of video memory was believed");
    CHECK(tinynv_mm_check_fw_carveout(&mm, top + TINYNV_FW_NONWPR_HEAP, top + TINYNV_FW_NONWPR_HEAP + 200 * M, line,
                                      sizeof line) == 0,
          "a non-wpr heap ending exactly at the manager's top should pass: %s", tinynv_last_error());
    CHECK(tinynv_mm_check_fw_carveout(&mm, top + TINYNV_FW_NONWPR_HEAP - 0x1000, top + TINYNV_FW_NONWPR_HEAP + 200 * M,
                                      line, sizeof line) != 0,
          "a non-wpr heap reaching one page into the manager's range was accepted");
  }


  const uint64_t round[] = {4096, 64 << 10, 1 << 20, 2 << 20, 8 << 20, 32 << 20};
  for (size_t i = 0; i < sizeof(round) / sizeof(*round); i++) take(round[i]);
  printf("  %d round allocations placed without overlap\n", nlive);
  while (nlive) give_back(0);


  const uint64_t awkward[] = {129 * 4, 509 * 4, 2051 * 4, 0x402000, 0x201000, 0x1001, 2 * 1024 * 1024 + 4096,
                              4 * 1024 * 1024 + 8192, 129 * 129 * 4, 509 * 4 * 33, 1, 0x300000 + 17};
  for (size_t i = 0; i < sizeof(awkward) / sizeof(*awkward); i++) take(awkward[i]);
  printf("  %d awkward allocations placed without overlap\n", nlive);


  for (int i = nlive - 1; i >= 0; i -= 2) give_back(i);
  int after_free = nlive;
  for (size_t i = 0; i < sizeof(awkward) / sizeof(*awkward); i++) take(awkward[i] + 4096);
  printf("  %d freed, %d more placed into the gaps\n", after_free, nlive - after_free);

  while (nlive) give_back(0);
  CHECK(nlive == 0, "%d allocations were still live at the end", nlive);


  for (size_t i = 0; i < sizeof(awkward) / sizeof(*awkward); i++) take(awkward[i]);
  printf("  %d placed again after everything was returned\n", nlive);
  while (nlive) give_back(0);


  {
    tinynv_vmap_t big, after;
    uint64_t whole = mm.pa.size + (64ull << 20);
    CHECK(tinynv_mm_alloc_buffer(&mm, whole, 0, 0, 0, 1, 0, &big) != 0, "an allocation larger than video memory succeeded");
    uint64_t most = mm.pa.size - (256ull << 20);
    int ok = tinynv_mm_alloc_buffer(&mm, most, 0, 0, 0, 1, 0, &after) == 0;
    CHECK(ok, "after a refused oversize allocation, %#llx of the %#llx managed bytes could not be allocated - the "
          "refused one kept what it had taken", (unsigned long long)most, (unsigned long long)mm.pa.size);
    if (ok) tinynv_vmap_free(&mm, &after);
    printf("  a refused oversize allocation gave back what it had taken: %s\n", ok ? "yes" : "NO");
  }


  {
    const uint64_t SPAN = 64u << 20;
    const uint64_t CHUNK = 4096;
    uint64_t base = mm.va_base + (1ull << 40);
    uint64_t before = mm.tables_made;

    tinynv_paddr_range_t one = {.paddr = 0x10000000, .size = SPAN};
    CHECK(!tinynv_mm_map_range(&mm, mm.root_page_table, base, SPAN, &one, 1, 0),
          "the contiguous mapping failed: %s", tinynv_last_error());
    uint64_t contiguous = mm.tables_made - before;
    CHECK(!tinynv_mm_unmap_range(&mm, mm.root_page_table, base, SPAN), "unmapping the contiguous range failed");


    before = mm.tables_made;
    const int N = 64;
    uint64_t scattered_base = mm.va_base + (2ull << 40);
    int placed = 0;
    for (int i = 0; i < N; i++) {
      tinynv_paddr_range_t bit = {.paddr = 0x20000000 + (uint64_t)i * CHUNK, .size = CHUNK};
      if (tinynv_mm_map_range(&mm, mm.root_page_table, scattered_base + (uint64_t)i * (1ull << 30), CHUNK, &bit, 1, 0))
        break;
      placed++;
    }
    uint64_t scattered = mm.tables_made - before;
    for (int i = 0; i < placed; i++)
      tinynv_mm_unmap_range(&mm, mm.root_page_table, scattered_base + (uint64_t)i * (1ull << 30), CHUNK);

    CHECK(placed == N, "only %d of %d scattered ranges could be mapped", placed, N);


    CHECK(scattered > contiguous,
          "scattered mapping cost %llu tables and contiguous cost %llu for %llu times fewer bytes - the shape is not "
          "the expensive thing after all, and guarantee 10's replacement needs rethinking",
          (unsigned long long)scattered, (unsigned long long)contiguous, (unsigned long long)(SPAN / (CHUNK * N)));


    {
      const uint64_t spacings[] = {4096, 64u << 10, 2u << 20, 512u << 20};
      double per_range[4] = {0};
      for (size_t si = 0; si < sizeof(spacings) / sizeof(*spacings); si++) {
        uint64_t sp = spacings[si], pb = mm.tables_made;
        uint64_t pbase = mm.va_base + (4ull << 40) + (uint64_t)si * (8ull << 40);
        int np = 0;
        for (int i = 0; i < 256; i++) {
          tinynv_paddr_range_t bit = {.paddr = 0x40000000 + (uint64_t)i * CHUNK, .size = CHUNK};
          if (tinynv_mm_map_range(&mm, mm.root_page_table, pbase + (uint64_t)i * sp, CHUNK, &bit, 1, 0)) break;
          np++;
        }
        per_range[si] = np ? (double)(mm.tables_made - pb) / (double)np : 0.0;
        for (int i = 0; i < np; i++)
          tinynv_mm_unmap_range(&mm, mm.root_page_table, pbase + (uint64_t)i * sp, CHUNK);
        CHECK(np == 256, "only %d of 256 ranges placed at %llu B spacing", np, (unsigned long long)sp);
      }


      CHECK(per_range[0] < per_range[2] && per_range[2] < per_range[3],
            "tables per range did not rise with VA spacing (%.3f, %.3f, %.3f) - the guest's cheap direction is not "
            "the one the budget assumes", per_range[0], per_range[2], per_range[3]);
      CHECK(per_range[3] <= 2.5,
            "a widely spaced range now costs %.3f tables, not ~2 - the saturation the worst case is computed from "
            "has moved and the page-table budget is understated", per_range[3]);

      const double SLAB_KIB = 2292144.0;
      double ranges = SLAB_KIB * 1024.0 / 4096.0;
      printf("  page-table budget: %.3f tables per 4 KiB range at 2 MiB spacing, %.3f saturated at 512 MiB; a %.2f "
             "GiB slab cut into %.0f ranges costs %.2f GiB of page tables - about one byte per byte of slab\n",
             per_range[2], per_range[3], SLAB_KIB / 1048576.0, ranges, ranges * per_range[2] * 4096.0 / 1073741824.0);
    }
    printf("  page tables per shape: %llu for %llu MiB contiguous, %llu for %llu x %llu KiB scattered "
           "(%llu times the bytes, %.0fx the tables)\n",
           (unsigned long long)contiguous, (unsigned long long)(SPAN >> 20), (unsigned long long)scattered,
           (unsigned long long)N, (unsigned long long)(CHUNK >> 10),
           (unsigned long long)(SPAN / (CHUNK * N)), contiguous ? (double)scattered / (double)contiguous : 0.0);
  }

  printf(fails ? "%d checks failed\n" : "all checks passed\n", fails);
  return fails ? 1 : 0;
}
