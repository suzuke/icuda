// Written for the port (phase 1b skeleton; libicuda/docs/port-status.md): not from macuda.
#include "gpu.h"
#include "nv_regs.h"
#ifdef ICUDA_TENSOR_UNLOCK
#include "tensor_unlock.h"
#else
#include "tensor_cut.h"
#endif
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)


static int seed(icd_dev_t *d) {
  icd_bar_t r;
  if (icd_bar_open(d, 0, 0, 0, &r) != ICD_OK) return -1;
  int rc = icd_wr32(&r, NV_PMC_BOOT_0, 0x196000a1u);
  rc |= icd_wr32(&r, NV_PMC_BOOT_42, NV_SET(NV_PMC_BOOT_42, ARCHITECTURE, 0x17) | NV_SET(NV_PMC_BOOT_42, IMPLEMENTATION, 6));
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK,
                 NV_SET(NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, READ_PROTECTION_LEVEL0, 1));
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0), 0xff);
  rc |= icd_wr32(&r, NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, 8192);
  return rc ? -1 : 0;
}

static uint32_t command(icd_dev_t *d) {
  uint32_t v = 0xffffffffu;
  icd_cfg_rd(d, 0x04, 2, &v);
  return v;
}

static void open_and_close(unsigned flags) {
  const char *how = flags & ICD_NULL_RPC ? "rpc windows" : "mapped windows";
  icd_dev_t *d;
  if (icd_open_null(flags, &d) != ICD_OK) { CHECK(0, "null device: %s", icd_last_error()); return; }
  CHECK(!seed(d), "%s: seeding the registers", how);
  static tinynv_gpu_t g;
  setenv("TINYNV_START_RESET", "1", 1);
  int rc = tinynv_gpu_open(&g, d);
  unsetenv("TINYNV_START_RESET");
  CHECK(rc == 0, "%s: tinynv_gpu_open on the null device: %s", how, tinynv_last_error());
  if (rc == 0) {
    unsigned long resets = 0;
    icd_null_counts(d, &resets, NULL);
    CHECK(resets == 1, "%s: the open reset the function once (%lu)", how, resets);
    CHECK(!strcmp(g.dev.chip_name, "GA106") && !strcmp(g.dev.fw_name, "ga102"), "%s: identified %s / %s", how,
          g.dev.chip_name, g.dev.fw_name);
    CHECK(g.dev.vram_size == (8192ull << 20) && g.dev.vram.size == (32ull << 20) && !g.dev.large_bar,
          "%s: vram %llu MB through a %llu MB window", how, (unsigned long long)(g.dev.vram_size >> 20),
          (unsigned long long)(g.dev.vram.size >> 20));
    CHECK((command(d) & 0x6) == 0x6, "%s: memory decode and bus mastering on after the open (%#x)", how, command(d));
    CHECK(tinynv_gpu_lost(&g) == 0 && tinynv_gpu_probe(&g, "the test") == 0, "%s: not lost", how);
    CHECK(tinynv_gpu_close(&g) == ICD_BM_OFF, "%s: gpu_close's quiesce reads back off", how);
    CHECK((command(d) & 0x4) == 0, "%s: bus mastering off after close (%#x)", how, command(d));
  } else {
    tinynv_dev_quiesce(&g.dev);
  }
  icd_close(d);
}


static void poll_on_latched(void) {
  icd_dev_t *d;
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK) { CHECK(0, "null device: %s", icd_last_error()); return; }
  static tinynv_dev_t dev;
  memset(&dev, 0, sizeof dev);
  dev.pci = d;
  CHECK(icd_bar_open(d, 0, 0, 0, &dev.mmio) == ICD_OK, "BAR0");
  uint32_t v;
  CHECK(icd_rd32(&dev.mmio, 3, &v) == ICD_EINVAL, "a misaligned read is refused and latches MISUSE");
  double t0 = tinynv_now_s();
  int rc = tinynv_wait_reg(&dev, NV_PMC_BOOT_0, 0xffffffffu, 0x12345678u, 10000, "the test's poll");
  double took = tinynv_now_s() - t0;
  CHECK(rc && took < 1.0, "the poll on a latched session ended in %.3f s (rc %d)", took, rc);
  CHECK(strstr(tinynv_last_error(), "the test's poll") && strstr(tinynv_last_error(), "session is lost"),
        "and says why: %s", tinynv_last_error());

  static tinynv_gpu_t g;
  memset(&g, 0, sizeof g);
  icd_lost_init(&g.lost, d, &dev.mmio);
  CHECK(tinynv_gpu_note_transport(&g, "the test") == TINYNV_LOST_SERVER, "a latched session is a lost transport (%s)",
        icd_lost_name(tinynv_gpu_lost(&g)));
  CHECK(tinynv_gpu_probe(&g, "the test") == -1 && strstr(tinynv_last_error(), "the gpu is lost"), "the probe refuses: %s",
        tinynv_last_error());
  icd_close(d);
}

static void tensor_cut(void) {
  unsetenv("TINYNV_TENSOR_UNLOCK");
#ifdef ICUDA_TENSOR_UNLOCK
  CHECK(tinynv_tensor_option_check() == 0, "unset: valid");
  setenv("TINYNV_TENSOR_UNLOCK", "1", 1);
  CHECK(tinynv_tensor_option_check() == 0, "unlock: valid");
  setenv("TINYNV_TENSOR_UNLOCK", "0", 1);
  CHECK(tinynv_tensor_option_check() == 0, "lock: valid");
  setenv("TINYNV_TENSOR_UNLOCK", "yes", 1);
  CHECK(tinynv_tensor_option_check() == -1, "invalid value refused");
#else
  CHECK(tinynv_tensor_unlock_cut() == 0, "unset: nothing");
  setenv("TINYNV_TENSOR_UNLOCK", "1", 1);
  CHECK(tinynv_tensor_unlock_cut() == -1 && strstr(tinynv_last_error(), "does not include the optional tensor unlock module") &&
        strstr(tinynv_last_error(), "make TENSOR_UNLOCK=1") && strstr(tinynv_last_error(), "Unset it to boot without it"),
        "set: refused by name: %s", tinynv_last_error());
#endif
  unsetenv("TINYNV_TENSOR_UNLOCK");
}

int main(void) {
  open_and_close(0);
  open_and_close(ICD_NULL_RPC);
  poll_on_latched();
  tensor_cut();
  printf(fails ? "open on the null device: %d of %d checks failed\n" : "open on the null device: all %d checks passed\n",
         fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
