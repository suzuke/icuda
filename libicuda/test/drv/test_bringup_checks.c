// Module C (docs/audit/C-bringup.md H2, M2, M7, L4, L18): bring-up's reads of the card's state, on a stub device whose
// registers and config space the test sets, and whose reads it can refuse.
//   - H2: an open that fails after bus mastering was turned on ends the session (LOST, naming it), keeps the cause as
//     the driver's error, writes no command register to undo it, and a second open on the session touches nothing;
//   - M2: the video memory size is bounded (all ones, too small, a refused read; a real size as the control);
//   - M7: a refused read is not a value: tinynv_wait_reg on a register whose all ones would match, and the boot
//     firmware's 0xff handshake in wait_gfw_ampere (through reset_cold);
//   - L18: reset_cold takes an all-ones region register for "unknown", not "down"; L4: a 0xffff command register.
// Each case runs in a child with a 5 s alarm.   usage: test_bringup_checks [CASE...]
#include "gpu.h"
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

#define BAR0 (16u << 20)
#define BAR1 (32u << 20)
static uint32_t *regs;               // BAR0
static uint8_t cfg[256];
static uint64_t refuse_off = ~0ull;  // a BAR0 read the "transport" refuses
static int cfg_writes, cmd_clears_master, resets;

static int reg_rd(const icd_bar_t *m, uint64_t off, void *dst, size_t n) {
  (void)m;
  if (off <= refuse_off && refuse_off < off + n) return ICD_REFUSED;
  memcpy(dst, (uint8_t *)regs + off, n);
  return ICD_OK;
}
static int reg_wr(const icd_bar_t *m, uint64_t off, const void *src, size_t n) {
  (void)m;
  memcpy((uint8_t *)regs + off, src, n);
  return ICD_OK;
}
static const struct icd_bar_ops reg_ops = {.rd = reg_rd, .wr = reg_wr};
static int s_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v) {
  (void)d;
  *v = 0;
  memcpy(v, cfg + off, size);
  return ICD_OK;
}
static int s_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v) {
  (void)d;
  cfg_writes++;
  if (off == 0x04 && !(v & 0x4)) {
    uint32_t was = 0;
    memcpy(&was, cfg + 4, 2);
    if (was & 0x4) cmd_clears_master++;
  }
  memcpy(cfg + off, &v, size);
  return ICD_OK;
}
// H2, the memory manager's start fails: a video memory window smaller than one page, so the page-table root cannot be
// zeroed through it (mmu.c zero_vram refuses, without a transport latch: no write is made)
static int tiny_bar1;
static int s_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size) {
  (void)d;
  if (base) *base = 0;
  if (size) *size = bar == 0 ? BAR0 : bar == 1 ? (tiny_bar1 ? 0x800 : BAR1) : 0;
  return ICD_OK;
}
static void *vram;
static int s_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out) {
  (void)d; (void)size;
  if (bar == 0) { out->ops = &reg_ops; out->flags = ICD_WIN_DEVICE; return ICD_OK; }
  out->ptr = (uint8_t *)vram + off;
  out->flags = ICD_WIN_DEVICE;
  return ICD_OK;
}
static int s_reset(icd_dev_t *d) { (void)d; resets++; return ICD_OK; }
static int s_fence(icd_dev_t *d) { (void)d; return ICD_OK; }
static int s_quiesce(icd_dev_t *d) { (void)d; return ICD_BM_OFF; }
static const struct icd_dev_ops stub_ops = {.cfg_rd = s_cfg_rd, .cfg_wr = s_cfg_wr, .bar_info = s_bar_info,
                                            .bar_open = s_bar_open, .fence = s_fence, .quiesce = s_quiesce, .reset = s_reset};
static icd_dev_t pci = {.ops = &stub_ops, .name = "stub"};

static void put_cfg(uint32_t off, uint32_t v, int n) { memcpy(cfg + off, &v, (size_t)n); }
static void reg(uint32_t off, uint32_t v) { regs[off / 4] = v; }
// an Ampere whose boot firmware has finished, 8 GB, nothing resident; config space of a 10de function with no
// capability list
static void card(void) {
  regs = calloc(1, BAR0);
  vram = calloc(1, BAR1);
  if (!regs || !vram) exit(2);
  pci.gen = atomic_load(&icd_proc_gen);
  pci.owner = getpid();
  pci.timeout_ms = ICD_TIMEOUT_DEFAULT_MS;
  put_cfg(0x00, 0x250410de, 4);
  put_cfg(0x04, 0x0002, 2);
  put_cfg(0x10, 0xfa000000, 4);
  reg(NV_PMC_BOOT_0, 0x196000a1u);
  reg(NV_PMC_BOOT_42, NV_SET(NV_PMC_BOOT_42, ARCHITECTURE, 0x17) | NV_SET(NV_PMC_BOOT_42, IMPLEMENTATION, 6));
  reg(NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, NV_SET(NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, READ_PROTECTION_LEVEL0, 1));
  reg(NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0), 0xff);
  reg(NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, 8192);
  setenv("TINYNV_START_RESET", "0", 1);
}
static int lost(char *why, size_t n) { return icd_state(&pci, why, n) == ICD_ST_LOST; }

// ---- H2 ----
static void open_control(void) {
  tinynv_gpu_t g;
  CHECK(!tinynv_gpu_open(&g, &pci), "the stub card did not open: %s", tinynv_last_error());
  CHECK(!lost(NULL, 0), "a good open latched the session");
}
static void open_fails_after_master(void) {
  reg(NV_PMC_BOOT_0, 0);   // "on the bus but not answering": refused after bus mastering went on
  tinynv_gpu_t g;
  int rc = tinynv_gpu_open(&g, &pci);
  char why[512] = "";
  CHECK(rc, "the open of a chip reading zero succeeded");
  CHECK(strstr(tinynv_last_error(), "reads zero") != NULL, "the cause was lost: %s", tinynv_last_error());
  CHECK(lost(why, sizeof why), "the session is not latched after the open failed with bus mastering on");
  CHECK(strstr(why, "bus mastering") != NULL, "the latch does not name bus mastering: %s", why);
  uint32_t cmd = 0;
  memcpy(&cmd, cfg + 4, 2);
  CHECK(cmd & 0x4, "bus mastering was not on (%#x): the case did not reach the point it tests", cmd);
  CHECK(!cmd_clears_master, "the driver wrote the command register to clear bus mastering itself");
  int before = cfg_writes;
  CHECK(tinynv_gpu_open(&g, &pci), "a second open on the ended session succeeded");
  CHECK(cfg_writes == before, "a second open on the ended session wrote config space (%d writes)", cfg_writes - before);
}
// The third step of the open, the memory manager, fails after bus mastering went on (its first allocation, the page
// table root, cannot be zeroed through a 2 KB window). Module D's gpu.c returned without ending the session
// (audit C-H2, wired after the merge): the card was left mastering with nobody to put it down.
static void open_fails_in_mm_init(void) {
  tiny_bar1 = 1;
  tinynv_gpu_t g;
  int rc = tinynv_gpu_open(&g, &pci);
  char why[512] = "";
  CHECK(rc, "the open succeeded with a 2 KB video memory window");
  CHECK(g.dev.vram_size != 0, "the open failed before the memory manager (%s): the case did not reach the point it tests",
        tinynv_last_error());
  CHECK(!g.mm.boot.alloc && !g.mm.pa.alloc && !g.mm.va, "the failed memory manager kept its allocators");
  CHECK(lost(why, sizeof why), "the session is not latched after the memory manager failed with bus mastering on (%s)",
        tinynv_last_error());
  CHECK(strstr(why, "bus mastering") != NULL, "the latch does not name bus mastering: %s", why);
  uint32_t cmd = 0;
  memcpy(&cmd, cfg + 4, 2);
  CHECK(cmd & 0x4, "bus mastering was not on (%#x): the case did not reach the point it tests", cmd);
  CHECK(!cmd_clears_master, "the driver wrote the command register to clear bus mastering itself");
  int before = cfg_writes;
  CHECK(tinynv_gpu_open(&g, &pci), "a second open on the ended session succeeded");
  CHECK(cfg_writes == before, "a second open on the ended session wrote config space (%d writes)", cfg_writes - before);
}
static void open_fails_before_master(void) {
  put_cfg(0x04, 0xffff, 2);   // L4: no command register
  tinynv_gpu_t g;
  CHECK(tinynv_gpu_open(&g, &pci), "an open with PCI_COMMAND reading 0xffff succeeded");
  CHECK(!cmd_clears_master && cfg_writes == 0, "%d config writes for a command register of 0xffff", cfg_writes);
  CHECK(!lost(NULL, 0), "a failure before bus mastering latched the session");
}
// ---- M2 ----
static void vram_size(uint32_t mb, int refuse, int want_ok) {
  reg(NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, mb);
  if (refuse) refuse_off = NV_PGC6_AON_SECURE_SCRATCH_GROUP_42;
  tinynv_gpu_t g;
  int rc = tinynv_gpu_open(&g, &pci);
  if (want_ok) CHECK(!rc && g.dev.vram_size == (uint64_t)mb << 20, "%u MB was refused: %s", mb, tinynv_last_error());
  else CHECK(rc, "%u MB%s was accepted (vram_size %#llx)", mb, refuse ? " from a refused read" : "",
             (unsigned long long)g.dev.vram_size);
}
static void vram_ok(void) { vram_size(32607, 0, 1); }
static void vram_all_ones(void) { vram_size(0xffffffffu, 0, 0); }
static void vram_small(void) { vram_size(128, 0, 0); }
static void vram_refused(void) { vram_size(8192, 1, 0); }
// ---- M7, L4, L18 ----
static void wait_reg_refused(void) {
  tinynv_dev_t d;
  memset(&d, 0, sizeof d);
  d.pci = &pci;
  CHECK(icd_bar_open(&pci, 0, 0, 0, &d.mmio) == ICD_OK, "BAR0");
  reg(0x1000, 0x12);
  CHECK(tinynv_wait_reg(&d, 0x1000, 0xff, 0x12, 100, "control") == 0, "the control wait failed: %s", tinynv_last_error());
  refuse_off = 0x1000;
  // all ones under the mask is exactly what a refused read returns
  int rc = tinynv_wait_reg(&d, 0x1000, 0xff, 0xff, 2000, "the test's wait");
  CHECK(rc, "a wait on a register the transport refused reported success");
}
static int reset_cold_setup(tinynv_dev_t *d) {
  memset(d, 0, sizeof *d);
  d->pci = &pci;
  if (icd_bar_open(&pci, 0, 0, 0, &d->mmio) != ICD_OK) return -1;
  d->cfg_saved = 1;
  d->cfg_cmd = 0x0006;
  d->cfg_bars[0] = 0xfa000000;
  put_cfg(0x04, 0x0006, 2);
  return 0;
}
static void reset_cold_control(void) {
  tinynv_dev_t d;
  CHECK(!reset_cold_setup(&d), "setup");
  CHECK(!tinynv_dev_reset_cold(&d), "a clean reset failed: %s", tinynv_last_error());
}
static void reset_cold_scratch_refused(void) {
  tinynv_dev_t d;
  CHECK(!reset_cold_setup(&d), "setup");
  refuse_off = NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0);   // the 0xff handshake, read as all ones
  CHECK(tinynv_dev_reset_cold(&d), "reset_cold succeeded with the boot firmware's handshake never read");
}
static void reset_cold_wpr2_all_ones(void) {
  tinynv_dev_t d;
  CHECK(!reset_cold_setup(&d), "setup");
  reg(NV_PFB_PRI_MMU_WPR2_ADDR_HI, 0xffffffffu);
  CHECK(tinynv_dev_reset_cold(&d), "reset_cold called a card cold whose region register reads all ones");
}
static void reset_cold_wpr2_refused(void) {
  tinynv_dev_t d;
  CHECK(!reset_cold_setup(&d), "setup");
  refuse_off = NV_PFB_PRI_MMU_WPR2_ADDR_HI;
  CHECK(tinynv_dev_reset_cold(&d), "reset_cold called a card cold from a refused region read");
}
static void reset_cold_cmd_ffff(void) {
  tinynv_dev_t d;
  CHECK(!reset_cold_setup(&d), "setup");
  put_cfg(0x04, 0xffff, 2);
  CHECK(tinynv_dev_reset_cold(&d), "reset_cold went on with PCI_COMMAND reading 0xffff");
  CHECK(cfg_writes == 0 && resets == 0, "%d config writes and %d resets for a command register of 0xffff", cfg_writes, resets);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    {"open_control", open_control}, {"open_fails_after_master", open_fails_after_master},
    {"open_fails_before_master", open_fails_before_master}, {"open_fails_in_mm_init", open_fails_in_mm_init},
    {"vram_ok", vram_ok}, {"vram_all_ones", vram_all_ones}, {"vram_small", vram_small}, {"vram_refused", vram_refused},
    {"wait_reg_refused", wait_reg_refused}, {"reset_cold_control", reset_cold_control},
    {"reset_cold_scratch_refused", reset_cold_scratch_refused}, {"reset_cold_wpr2_all_ones", reset_cold_wpr2_all_ones},
    {"reset_cold_wpr2_refused", reset_cold_wpr2_refused}, {"reset_cold_cmd_ffff", reset_cold_cmd_ffff},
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
      card();
      cases[i].fn();
      _exit(fails ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) printf("  FAIL: %s: killed by signal %d%s\n", cases[i].name, WTERMSIG(st), WTERMSIG(st) == SIGALRM ? " (a hang)" : "");
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { failed++; printf("  case %s: FAILED\n", cases[i].name); }
  }
  if (failed) { printf("bringup_checks: %d of %d cases failed\n", failed, total); return 1; }
  printf("bringup_checks: all %d cases passed\n", total);
  return 0;
}
