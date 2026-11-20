// Module C (docs/audit/C-bringup.md M1): the memory manager's size arithmetic, on a fake card (the stub test_mm uses).
// Each case runs in a child with a 5 s alarm, so the hang M1 describes is a failure of that case and not of the run.
//   usage: test_mm_bounds [CASE...]
#include "mmu.h"
#include "nv_regs.h"
#include "tinynv_internal.h"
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
static icd_dev_t stub_pci = {.ops = &stub_ops, .name = "test"};
static uint32_t *regs;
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
  dev.mmu_ver = 3;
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

// a positive control: an ordinary allocation is granted, covers the ask and is mapped at both ends
static void control(void) {
  tinynv_vmap_t m;
  CHECK(!tinynv_mm_alloc_buffer(&mm, 3 << 20, 0, 0, 0, 1, 0, &m), "a 3 MB buffer was refused: %s", tinynv_last_error());
  CHECK(m.size >= (3u << 20) && mapped(m.va) && mapped(m.va + m.size - 4096), "the 3 MB buffer is not mapped");
  tinynv_vmap_free(&mm, &m);
}
// M1 probe vawrap: within 2 MB of 2^64 the size rounded to 0 and came back as success with nothing mapped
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
// M1 probe va: for a size of 2^63 or more the alignment loop's `want` shifted to 0 and never stopped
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

static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"control", control}, {"buffer_near_2_64", buffer_near_2_64}, {"va_2_63", va_2_63},
    {"valloc_near_2_64", valloc_near_2_64}, {"palloc_wrap", palloc_wrap},
};

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int ncase = (int)(sizeof cases / sizeof *cases), total = 0;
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
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { fails++; printf("  case %s: FAILED\n", cases[i].name); }
  }
  if (fails) { printf("mm_bounds: %d of %d cases failed\n", fails, total); return 1; }
  printf("mm_bounds: all %d cases passed\n", total);
  return 0;
}
