// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/gpu.c.


#include "gpu.h"
#include "tinynv_internal.h"
#include "nv_regs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef ICUDA_TENSOR_UNLOCK
#include "tensor_unlock.h"
#include "tensor_unlock_state.h"
#else
#include "tensor_cut.h"
#endif

int tinynv_gpu_open(tinynv_gpu_t *g, icd_dev_t *pci) {
#ifdef ICUDA_TENSOR_UNLOCK
  if (tinynv_tensor_option_check()) return -1;
#else
  if (tinynv_tensor_unlock_cut()) return -1;
#endif
  memset(g, 0, sizeof(*g));
  icd_lost_init(&g->lost, pci, &g->dev.mmio);
  if (tinynv_dev_early_init(&g->dev, pci)) return -1;
  if (tinynv_dev_mmu_init(&g->dev)) return -1;


  if (tinynv_mm_init(&g->mm, &g->dev)) { tinynv_dev_open_failed(&g->dev); return -1; }
  g->flcn.gpu = g;
  g->gsp.gpu = g;
  return 0;
}

int tinynv_gpu_init_sw(tinynv_gpu_t *g) {
  if (tinynv_flcn_init_sw(g)) return -1;
  return tinynv_gsp_init_sw(g);
}

int tinynv_gpu_init_hw(tinynv_gpu_t *g) {
  if (tinynv_flcn_init_hw(g)) return -1;
  return tinynv_gsp_init_hw(g);
}


static int unmake_boot(tinynv_gpu_t *g) {


  if (tinynv_dev_reset_cold_no_master(&g->dev)) return -1;
#ifdef ICUDA_TENSOR_UNLOCK
  tinynv_tensor_cleanup(g);
#endif
  tinynv_gsp_fini(g);
  tinynv_flcn_fini(g);
  memset(&g->gsp, 0, sizeof(g->gsp));
  memset(&g->flcn, 0, sizeof(g->flcn));
  g->flcn.gpu = g;
  g->gsp.gpu = g;
  return tinynv_dev_resume_master(&g->dev);
}

int tinynv_gpu_boot_firmware(tinynv_gpu_t *g) {


  int attempts = nv_live(g->dev.pci) && !g->dev.fmc_boot ? 6 : 1;
  { const char *e = getenv("TINYNV_BOOT_ATTEMPTS"); if (e && *e && atoi(e) > 0) attempts = atoi(e); }
  for (int attempt = 1;; attempt++) {
    if (tinynv_gpu_init_sw(g)) return -1;
    if (!tinynv_gpu_init_hw(g)) {
      if (attempt > 1) fprintf(stderr, "tinynv: the firmware came up on boot attempt %d\n", attempt);
      return 0;
    }
#ifdef ICUDA_TENSOR_UNLOCK

    if (g->tensor.pending) {
      char why[512];
      snprintf(why, sizeof why, "%s", tinynv_last_error());
      int retry = tinynv_tensor_retry_after_reset(1, g->tensor.retry, attempt, attempts);
      fprintf(stderr, "tinynv: tensor transaction requires a cold reset (%s)\n", why);
      if (unmake_boot(g))
        return g->tensor.pending
          ? tinynv_fail("%s; device reset failed; retaining DMA buffers until device quiesce", why)
          : tinynv_fail("%s; bus mastering did not resume after cold-reset cleanup", why);
      if (!retry) return tinynv_fail("%s", why);
      continue;
    }
#endif
    if (attempt >= attempts || !g->gsp.init_timed_out) return -1;
    char why[512];
    snprintf(why, sizeof why, "%s", tinynv_last_error());
    fprintf(stderr, "tinynv: boot attempt %d did not finish (%s)%s; tearing the firmware down and booting again\n",
            attempt, why, g->dev.windows_restored ? " - the card's configuration had been cleared under it" : "");
    if (unmake_boot(g)) {
      fprintf(stderr, "tinynv: could not undo the failed boot (%s), so there will be no second attempt\n", tinynv_last_error());
      return tinynv_fail("%s", why);
    }
  }
}


int tinynv_gpu_unload(tinynv_gpu_t *g) {
  if (!g->gsp.up) return 0;
  if (tinynv_gpu_lost(g)) {
    fprintf(stderr, "libtinynv: the gpu is lost, so gsp-rm is not told to unload\n");
    return -1;
  }
  if (!nv_live(g->dev.pci)) return 0;
  const char *knob = getenv("TINYNV_UNLOAD");


  if (g->dev.fmc_boot) {
    if (!knob || strcmp(knob, "1")) return 0;
    if (tinynv_gsp_unload(g)) {
      fprintf(stderr, "libtinynv: the unload did not complete: %s. The next open will reset the card\n", tinynv_last_error());
      return -1;
    }
    double t0 = tinynv_now_s();
    uint32_t cpuctl;

    while (!NV_GET(cpuctl = tinynv_rd32(&g->dev, g->flcn.falcon + NV_PRISCV_RISCV_CPUCTL), NV_PRISCV_RISCV_CPUCTL, HALTED) &&
           !nv_dead(g->dev.pci) && tinynv_now_s() - t0 < 5.0) {}
    if (nv_dead(g->dev.pci)) return tinynv_fail_xport(g->dev.pci, ICD_ELOST, "waiting for the risc-v halt after the unload");
    uint32_t wpr2 = tinynv_rd32(&g->dev, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    fprintf(stderr, "libtinynv: chain-of-trust unload: riscv %s after %.2f s (cpuctl %#x), WPR2 %s\n",
            NV_GET(cpuctl, NV_PRISCV_RISCV_CPUCTL, HALTED) ? "halted" : "NOT halted", tinynv_now_s() - t0, cpuctl,
            wpr2 ? "STILL UP - the next open will reset the card" : "down - the next open is cold");
    return 0;
  }
  if (knob && !strcmp(knob, "0")) {
    fprintf(stderr, "libtinynv: TINYNV_UNLOAD=0: gsp-rm is left resident, and the next open will reset the card first\n");
    return 0;
  }
  if (tinynv_flcn_unload_prepare(g) || tinynv_gsp_unload(g) || tinynv_flcn_unload_hw(g)) {
    fprintf(stderr, "libtinynv: the unload did not complete: %s. The card is left as it is; the next open will reset it, "
                    "and if that fails too a replug re-enumerates it\n", tinynv_last_error());
    return -1;
  }
  return 0;
}

int tinynv_gpu_close(tinynv_gpu_t *g) {


  int unloaded = tinynv_gpu_unload(g);
  char unload_why[256] = "";
  if (unloaded) snprintf(unload_why, sizeof unload_why, "%s", tinynv_last_error());


  int bm = tinynv_dev_quiesce(&g->dev);
  if (bm != ICD_BM_OFF) {
    fprintf(stderr, "libtinynv: bus mastering not confirmed off: the gsp queues and falcon images are left to the "
                    "session's end, not freed\n");
    return bm;
  }
#ifdef ICUDA_TENSOR_UNLOCK
  tinynv_tensor_cleanup(g);
#endif
  tinynv_gsp_fini(g);
  tinynv_flcn_fini(g);
  if (unloaded)
    return tinynv_fail("the firmware was not unloaded (%s); bus mastering is off and its memory was given back, and the "
                       "next open resets the card", unload_why);
  return bm;
}
