// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/dev.c.


// This mirrors tinygrad's NVDev._early_ip_init and _early_mmu_init operation for operation, because the python driver is
// the oracle: run this against a recorded boot and any difference is a difference in logic.
#include "dev.h"
#include "tinynv_internal.h"
#include <stdlib.h>
#include "nv_regs.h"
#include "nv_structs.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PCI_COMMAND 0x04
#define PCI_COMMAND_MEMORY 0x2
#define PCI_COMMAND_MASTER 0x4

static void sleep_ms(int ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}


static int cfg_rd(icd_dev_t *p, uint32_t off, uint32_t size, uint32_t *v) { return icd_cfg_rd(p, off, size, v); }

#define cfg_peek tinynv_cfg_peek
static int cfg_fail(icd_dev_t *p, int rc, const char *what) { return tinynv_fail_xport(p, rc, what); }


static int cfg_write_flush(tinynv_dev_t *d, uint32_t off, uint32_t val, uint32_t size) {
  uint32_t back;
  int rc = icd_cfg_wr(d->pci, off, size, val);
  if (rc == ICD_OK) rc = cfg_rd(d->pci, off, size, &back);
  return rc == ICD_OK ? 0 : cfg_fail(d->pci, rc, "a config write (and its read-back)");
}

uint32_t tinynv_rd32(tinynv_dev_t *d, uint64_t off) { return nv_rd32(&d->mmio, off); }
void tinynv_wr32(tinynv_dev_t *d, uint64_t off, uint32_t v) { nv_wr32(&d->mmio, off, v); }
int tinynv_rd32_chk(tinynv_dev_t *d, uint64_t off, uint32_t *v, const char *what) {
  *v = tinynv_rd32(d, off);
  if (nv_dead(d->pci)) { tinynv_fail_xport(d->pci, ICD_ELOST, what); return -1; }
  return 0;
}


int tinynv_wait_reg(tinynv_dev_t *d, uint64_t off, uint32_t mask, uint32_t want, int timeout_ms, const char *what) {
  double deadline = tinynv_now_s() + timeout_ms / 1000.0;
  uint32_t v;
  do {


    if (tinynv_rd32_chk(d, off, &v, what)) return -1;
    if ((v & mask) == want) return 0;
  } while (tinynv_now_s() < deadline);
  return tinynv_fail("%s: register %#llx read %#x (wanted %#x under %#x) after %d ms",
                     what, (unsigned long long)off, v, want, mask, timeout_ms);
}


static int wait_gfw_ampere(tinynv_dev_t *d, int timeout_ms) {
  double deadline = tinynv_now_s() + timeout_ms / 1000.0;
  uint32_t plm = 0, scratch = 0;
  do {
    if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, &plm, "waiting for the boot firmware")) return -1;
    if (!NV_GET(plm, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05_PRIV_LEVEL_MASK, READ_PROTECTION_LEVEL0)) continue;

    if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_05(0), &scratch, "waiting for the boot firmware")) return -1;
    if ((scratch & 0xff) == 0xff) return 0;
  } while (tinynv_now_s() < deadline);
  return tinynv_fail("the boot firmware did not finish in %d ms (privilege mask %#x, scratch %#x)", timeout_ms, plm, scratch);
}

static const char *arch_prefix(uint32_t arch) {
  switch (arch) {
    case 0x17: return "GA1";
    case 0x19: return "AD1";
    case 0x1b: return "GB2";
    default: return NULL;
  }
}

static const char *fw_dir(const char *chip_name) {
  if (!strncmp(chip_name, "GB2", 3)) return "gb202";
  if (!strncmp(chip_name, "AD1", 3)) return "ad102";
  if (!strncmp(chip_name, "GA1", 3)) return "ga102";
  return NULL;
}


static int warm_reset(tinynv_dev_t *d, icd_dev_t *pci, uint32_t wpr2_hi) {
  if (wpr2_hi)
    fprintf(stderr, "tinynv: a firmware is resident (write-protected region hi %#x) - the last run did not unload it. "
                    "Resetting the card\n", wpr2_hi);
  else
    fprintf(stderr, "tinynv: no resident firmware; bus mastering cleared and the card reset anyway (every open resets; "
                    "TINYNV_START_RESET=0 skips it)\n");

  uint32_t vd, bars[ICD_MAX_BARS], cmd;
  int rc = cfg_rd(pci, 0x00, 4, &vd);
  for (int i = 0; i < ICD_MAX_BARS && rc == ICD_OK; i++) rc = cfg_rd(pci, 0x10 + 4 * i, 4, &bars[i]);
  if (rc == ICD_OK) rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "the config snapshot before the reset");


  if ((vd & 0xffff) != 0x10de || cmd == 0xffff)
    return tinynv_fail("the config snapshot before the reset is not an nvidia function's (vendor/device %#x, command "
                       "%#x): the reset would have nothing to compare against", vd, cmd);

  if (cfg_write_flush(d, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER, 2)) return -1;
  double t0 = tinynv_now_s();
  if ((rc = icd_reset(pci)) != ICD_OK) return cfg_fail(pci, rc, "the function level reset");


  uint32_t now = 0xffffffff;
  double deadline = tinynv_now_s() + 10.0;

  while ((rc = cfg_rd(pci, 0x00, 4, &now)) == ICD_OK && now != vd && tinynv_now_s() < deadline) sleep_ms(10);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "waiting for the card to come back from its reset");
  if (now != vd) return tinynv_fail("the card did not come back from its reset in 10 s: vendor/device reads %#x, was %#x", now, vd);
  double back = tinynv_now_s() - t0;

  int restored = 0;
  for (int i = 0; i < ICD_MAX_BARS; i++) {
    uint32_t v;

    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading a BAR after the reset");
    if (v == bars[i]) continue;

    if ((rc = icd_cfg_wr(pci, 0x10 + 4 * i, 4, bars[i])) != ICD_OK) return cfg_fail(pci, rc, "restoring a BAR after the reset");

    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading back a restored BAR");
    if (v != bars[i]) return tinynv_fail("BAR %d reads %#x after it was restored to %#x", i, v, bars[i]);
    restored++;
  }
  fprintf(stderr, "tinynv: the card answered %.2f s after the reset%s\n", back,
          restored ? " and its bars had been cleared; put back from the snapshot" : "");
  return 0;
}


int tinynv_dev_start_reset_rule(uint32_t wpr2, const char *start_reset, const char *unload, int chain_of_trust) {
  if (wpr2 == 0xffffffff) return 0;
  if (wpr2 != 0) return 1;
  if (start_reset && *start_reset) return *start_reset != '0';
  if (unload && !strcmp(unload, "1")) return 0;
  return chain_of_trust;
}

void tinynv_dev_open_failed(tinynv_dev_t *d) {
  if (d->master_on && d->pci && !nv_dead(d->pci))
    icd_latch(d->pci, ICD_ST_LOST, "the open failed after bus mastering was turned on (%s); the session ends so that its "
              "owner clears bus mastering", tinynv_last_error());
  icd_bar_close(&d->mmio);
  icd_bar_close(&d->vram);
}

static int early_init(tinynv_dev_t *d, icd_dev_t *pci);
int tinynv_dev_early_init(tinynv_dev_t *d, icd_dev_t *pci) {
  if (!early_init(d, pci)) return 0;
  tinynv_dev_open_failed(d);
  return -1;
}

static int early_init(tinynv_dev_t *d, icd_dev_t *pci) {
  memset(d, 0, sizeof(*d));
  d->pci = pci;
  int rc = icd_bar_open(pci, 0, 0, 0, &d->mmio);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "opening BAR0");


  uint32_t wpr2 = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  d->wpr2_was_up = wpr2 != 0 && wpr2 != 0xffffffff;


  // RESET ON EVERY OPEN, not only when firmware is resident (B, 2026-10-14; ported from EGPU/cuda-shim 7655bf9).
  const char *sr = getenv("TINYNV_START_RESET"), *ul = getenv("TINYNV_UNLOAD");
  int unload_flow = ul && !strcmp(ul, "1");


  int cot = 0;
  if (wpr2 == 0 && !(sr && *sr) && !unload_flow)
    cot = NV_GET(tinynv_rd32(d, NV_PMC_BOOT_42), NV_PMC_BOOT_42, ARCHITECTURE) >= 0x1a;
  d->start_reset = tinynv_dev_start_reset_rule(wpr2, sr, ul, cot);
  if (wpr2 == 0 && !d->start_reset && !(sr && *sr))
    fprintf(stderr, "tinynv: no resident firmware and %s, so the card opens cold without a reset (TINYNV_START_RESET=1 "
                    "forces one)\n", unload_flow ? "TINYNV_UNLOAD=1 (this board unloads at exit)"
                                               : "a VBIOS-boot card (it unloads at exit by default)");
  if (d->start_reset && warm_reset(d, pci, d->wpr2_was_up ? wpr2 : 0)) return -1;


  uint32_t cmd;
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND");

  if (cmd == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff: the function does not answer in config space");
  d->master_on = 1;
  if (cfg_write_flush(d, PCI_COMMAND, cmd | PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY, 2)) return -1;


  if (wpr2 == 0xffffffff) {
    wpr2 = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    if (wpr2 && wpr2 != 0xffffffff) {
      fprintf(stderr, "tinynv: with the memory window back on, the write-protected region reads %#x: a firmware IS "
                      "resident and the first reading could not see it\n", wpr2);
      d->wpr2_was_up = 1;
      if (warm_reset(d, pci, wpr2)) return -1;
      uint32_t cmd2;
      if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd2)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND");
      if (cmd2 == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff after the reset: the function does not answer");
      if (cfg_write_flush(d, PCI_COMMAND, cmd2 | PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY, 2)) return -1;
    }
  }


  d->chip_id = tinynv_rd32(d, NV_PMC_BOOT_0);
  if (d->chip_id == 0xffffffff)
    return tinynv_fail("the gpu reads all ones: it has fallen off the bus, or its memory window is not enabled");
  if (d->chip_id == 0)
    return tinynv_fail("the gpu reads zero: it is on the bus but not answering - halted, in reset, or not yet back from "
                       "being put down. A replug re-enumerates it; tools/nv_quiesce.sh does not wake it.");


  if (nv_live(pci)) {

    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &d->cfg_cmd)) != ICD_OK) return cfg_fail(pci, rc, "the config snapshot");
    for (int i = 0; i < 6; i++)
      if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &d->cfg_bars[i])) != ICD_OK) return cfg_fail(pci, rc, "the config snapshot");
    d->cfg_saved = 1;


    uint32_t cap = 0, id;
    if ((rc = cfg_rd(pci, 0x34, 1, &cap)) != ICD_OK) return cfg_fail(pci, rc, "reading the capability pointer");
    cap &= 0xfc;
    for (int guard = 0; cap && cap != 0xfc && guard < 48; guard++) {
      if ((rc = cfg_rd(pci, cap, 1, &id)) != ICD_OK) return cfg_fail(pci, rc, "walking the capability list");
      if (id == 0x10) { d->pcie_cap = cap; break; }
      if ((rc = cfg_rd(pci, cap + 1, 1, &cap)) != ICD_OK) return cfg_fail(pci, rc, "walking the capability list");
      cap &= 0xfc;
    }
    unsigned gen = 0, width = 0;
    tinynv_dev_link(d, &gen, &width);


    const char *t = getenv("TINYNV_LINK_TARGET");
    if (t && *t && d->pcie_cap) {
      uint32_t lc2, want = (uint32_t)atoi(t) & 0xf;

      if ((rc = cfg_rd(pci, d->pcie_cap + 0x30, 2, &lc2)) != ICD_OK) return cfg_fail(pci, rc, "reading link control 2");
      if ((rc = icd_cfg_wr(pci, d->pcie_cap + 0x30, 2, (lc2 & ~0xfu) | want)) != ICD_OK)
        return cfg_fail(pci, rc, "TINYNV_LINK_TARGET: writing link control 2");
      fprintf(stderr, "tinynv: link control 2 target speed set to gen%u (was gen%u)\n", want, lc2 & 0xf);
    }
    fprintf(stderr, "tinynv: pcie link x%u at gen%u (%s), target gen%u\n", width, gen,
            gen == 1 ? "2.5 GT/s" : gen == 2 ? "5 GT/s" : gen == 3 ? "8 GT/s" : gen == 4 ? "16 GT/s" : gen == 5 ? "32 GT/s" : "?",
            d->pcie_cap ? cfg_peek(pci, d->pcie_cap + 0x30, 2) & 0xf : 0);
  }

  uint32_t boot42 = tinynv_rd32(d, NV_PMC_BOOT_42);
  d->architecture = NV_GET(boot42, NV_PMC_BOOT_42, ARCHITECTURE);
  d->implementation = NV_GET(boot42, NV_PMC_BOOT_42, IMPLEMENTATION);

  const char *prefix = arch_prefix(d->architecture);
  if (!prefix) return tinynv_fail("architecture %#x is not one this driver knows (boot42 %#x)", d->architecture, boot42);
  snprintf(d->chip_name, sizeof(d->chip_name), "%s%02u", prefix, d->implementation);
  const char *fw = fw_dir(d->chip_name);
  if (!fw) return tinynv_fail("no firmware directory for %s", d->chip_name);
  snprintf(d->fw_name, sizeof(d->fw_name), "%s", fw);


  d->fmc_boot = d->architecture >= 0x1a;
  d->mmu_ver = d->fmc_boot ? 3 : 2;


  d->class_gpfifo = TINYNV_CLASS_GPFIFO_AMPERE;
  d->class_compute = TINYNV_CLASS_COMPUTE_AMPERE;
  d->class_dma_copy = TINYNV_CLASS_DMA_COPY_AMPERE;
  if (d->architecture == 0x19) d->class_compute = TINYNV_CLASS_COMPUTE_ADA;
  else if (d->architecture >= 0x1b) {
    d->class_gpfifo = TINYNV_CLASS_GPFIFO_BLACKWELL;
    d->class_compute = TINYNV_CLASS_COMPUTE_BLACKWELL;
    d->class_dma_copy = TINYNV_CLASS_DMA_COPY_BLACKWELL;
  }


  if (d->fmc_boot ? tinynv_wait_reg(d, NV_THERM_I2CS_SCRATCH, 0xffffffff, 0xff, 10000, "waiting for the boot firmware")
                  : wait_gfw_ampere(d, 10000)) return -1;


  d->wpr2_hi_now = wpr2;
  if (d->wpr2_was_up) {
    d->wpr2_hi_now = tinynv_rd32(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    if (d->wpr2_hi_now == 0xffffffff) return tinynv_fail("the gpu reads all ones after its reset: the memory window did not come back");
    if (d->wpr2_hi_now)
      return tinynv_fail("the reset did not tear the write-protected region down (hi still %#x): gsp-rm cannot be booted "
                         "over a live one, and NVIDIA's own driver refuses to try. A replug re-enumerates the card. To need "
                         "no reset at all, let a run unload the firmware on its way out (TINYNV_UNLOAD=1, the default)",
                         d->wpr2_hi_now);
    fprintf(stderr, "tinynv: the write-protected region is down after the reset; booting the card cold\n");
  }
  return 0;
}


int tinynv_dev_restore_decode(tinynv_dev_t *d) {
  icd_dev_t *pci = d->pci;
  if (!d->cfg_saved) return 0;


  uint32_t vd, cmd, v;
  int rc;
  if ((rc = cfg_rd(pci, 0x00, 4, &vd)) != ICD_OK) return cfg_fail(pci, rc, "reading vendor/device to check the windows");
  if (vd == 0xffffffffu || vd == 0) return 0;
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND to check the windows");
  int lost = (cmd & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) != (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
  for (int i = 0; i < 6; i++) {
    if ((rc = cfg_rd(pci, 0x10 + 4 * i, 4, &v)) != ICD_OK) return cfg_fail(pci, rc, "reading a BAR to check the windows");
    lost |= v != d->cfg_bars[i];
  }
  if (!lost) return 0;


  int back = icd_cfg_wr(pci, PCI_COMMAND, 2, cmd & ~(uint32_t)PCI_COMMAND_MEMORY) == ICD_OK;
  for (int i = 0; i < 6; i++) back &= icd_cfg_wr(pci, 0x10 + 4 * i, 4, d->cfg_bars[i]) == ICD_OK;
  back &= cfg_write_flush(d, PCI_COMMAND, d->cfg_cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER, 2) == 0;

  for (int i = 0; i < 6; i++) back &= cfg_rd(pci, 0x10 + 4 * i, 4, &v) == ICD_OK && v == d->cfg_bars[i];
  uint32_t now = cfg_peek(pci, PCI_COMMAND, 2);
  d->windows_restored++;
  d->windows_restored_at = tinynv_now_s();
  unsigned lgen = 0, lw = 0;
  tinynv_dev_link(d, &lgen, &lw);
  fprintf(stderr, "tinynv: the card had lost its windows under a running firmware (command %#06x, first base address "
                  "%#x, link now x%u gen%u); written back from what it reported when it was opened - command %#06x, %s\n",
          cmd, d->cfg_bars[0], lw, lgen, now, back ? "all six base address registers read back correctly" : "THEY DID NOT TAKE");

  if (!back) return tinynv_fail("the card's windows were cleared and could not be put back (command %#06x after the restore)", now);
  return 1;
}

void tinynv_dev_link(tinynv_dev_t *d, unsigned *gen, unsigned *width) {
  *gen = 0; *width = 0;
  if (!d->pcie_cap) return;
  uint32_t ls;
  if (cfg_rd(d->pci, d->pcie_cap + 0x12, 2, &ls) != ICD_OK || ls == 0xffff) return;
  *gen = ls & 0xf; *width = (ls >> 4) & 0x3f;
}

static int reset_cold(tinynv_dev_t *d, int no_master) {
  icd_dev_t *pci = d->pci;
  if (!d->cfg_saved) return tinynv_fail("no configuration snapshot to put back after a reset");
  uint32_t vd, cmd;
  int rc = cfg_rd(pci, 0x00, 4, &vd);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "reading vendor/device before a reset");
  if (vd == 0xffffffffu || vd == 0) return tinynv_fail("the card does not answer in config space (%#x): a reset cannot reach it", vd);
  if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "reading PCI_COMMAND before a reset");
  if (cmd == 0xffff) return tinynv_fail("PCI_COMMAND reads 0xffff before a reset: the function does not answer");
  if (cfg_write_flush(d, PCI_COMMAND, cmd & ~PCI_COMMAND_MASTER, 2)) return -1;
  if (no_master) {
    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "verifying bus master off before the reset");
    if (cmd == 0xffff || (cmd & PCI_COMMAND_MASTER)) return tinynv_fail("bus master not verified off before the reset (PCI_COMMAND %#x)", cmd);
  }
  double t0 = tinynv_now_s();
  if ((rc = icd_reset(pci)) != ICD_OK) return cfg_fail(pci, rc, "the function level reset");
  uint32_t now = 0xffffffff;
  double deadline = tinynv_now_s() + 10.0;
  while ((rc = cfg_rd(pci, 0x00, 4, &now)) == ICD_OK && now != vd && tinynv_now_s() < deadline) sleep_ms(10);
  if (rc != ICD_OK) return cfg_fail(pci, rc, "waiting for the card to come back from its reset");
  if (now != vd) return tinynv_fail("the card did not come back from its reset in 10 s: vendor/device reads %#x, was %#x", now, vd);


  for (int i = 0; i < 6; i++)
    if ((rc = icd_cfg_wr(pci, 0x10 + 4 * i, 4, d->cfg_bars[i])) != ICD_OK) return cfg_fail(pci, rc, "restoring a BAR after the reset");
  uint32_t restore_cmd = d->cfg_cmd | PCI_COMMAND_MEMORY;
  restore_cmd = no_master ? restore_cmd & ~PCI_COMMAND_MASTER : restore_cmd | PCI_COMMAND_MASTER;
  if (cfg_write_flush(d, PCI_COMMAND, restore_cmd, 2)) return -1;
  if (no_master) {
    if ((rc = cfg_rd(pci, PCI_COMMAND, 2, &cmd)) != ICD_OK) return cfg_fail(pci, rc, "verifying memory decode and bus master after the reset");
    if (cmd == 0xffff || (cmd & (PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY)) != PCI_COMMAND_MEMORY)
      return tinynv_fail("memory decode or bus master not verified after the reset (PCI_COMMAND %#x)", cmd);
  }
  uint32_t id;
  if (tinynv_rd32_chk(d, NV_PMC_BOOT_0, &id, "reading the chip id after the reset")) return -1;
  if (id == 0xffffffffu || id == 0) return tinynv_fail("after the reset the chip id reads %#x: the windows did not come back", id);
  if (d->fmc_boot ? tinynv_wait_reg(d, NV_THERM_I2CS_SCRATCH, 0xffffffff, 0xff, 10000, "waiting for the boot firmware after the reset")
                  : wait_gfw_ampere(d, 10000)) return -1;


  uint32_t wpr2;
  if (tinynv_rd32_chk(d, NV_PFB_PRI_MMU_WPR2_ADDR_HI, &wpr2, "reading the write-protected region after the reset")) return -1;
  if (wpr2 == 0xffffffffu)
    return tinynv_fail("after the reset the write-protected region reads all ones: the window is not decoding, so whether "
                       "the card is cold is unknown");
  if (wpr2) return tinynv_fail("the reset left the write-protected region up (hi %#x): the card is not cold", wpr2);
  d->wpr2_hi_now = 0;
  d->wpr2_was_up = 1;
  fprintf(stderr, "tinynv: the card was reset and is cold again %.2f s later: configuration put back, boot firmware done, region down\n",
          tinynv_now_s() - t0);
  return 0;
}
int tinynv_dev_reset_cold(tinynv_dev_t *d) { return reset_cold(d, 0); }
int tinynv_dev_reset_cold_no_master(tinynv_dev_t *d) { return reset_cold(d, 1); }

int tinynv_dev_resume_master(tinynv_dev_t *d) {
  uint32_t cmd;
  int rc = cfg_rd(d->pci, PCI_COMMAND, 2, &cmd);
  if (rc != ICD_OK) return cfg_fail(d->pci, rc, "reading PCI_COMMAND before resuming bus mastering");
  if (cmd == 0xffff || !(cmd & PCI_COMMAND_MEMORY) || (cmd & PCI_COMMAND_MASTER))
    return tinynv_fail("the cold card is not ready to resume bus mastering (PCI_COMMAND %#x)", cmd);


  d->master_on = 1;
  if (cfg_write_flush(d, PCI_COMMAND, cmd | PCI_COMMAND_MASTER, 2)) return -1;
  if ((rc = cfg_rd(d->pci, PCI_COMMAND, 2, &cmd)) != ICD_OK)
    return cfg_fail(d->pci, rc, "verifying bus mastering after the cold reset");
  if (cmd == 0xffff || !(cmd & PCI_COMMAND_MASTER))
    return tinynv_fail("bus mastering did not resume after the cold reset (PCI_COMMAND %#x)", cmd);
  return 0;
}

static int mmu_init(tinynv_dev_t *d) {


  uint32_t mb = 0;
  if (tinynv_rd32_chk(d, NV_PGC6_AON_SECURE_SCRATCH_GROUP_42, &mb, "reading the video memory size")) return -1;
  if (mb < TINYNV_VRAM_MIN_MB || mb > TINYNV_VRAM_MAX_MB)
    return tinynv_fail("the gpu reports %u MB of video memory (%#x): outside the %u MB .. %u MB this driver lays out", mb, mb,
                       TINYNV_VRAM_MIN_MB, TINYNV_VRAM_MAX_MB);
  d->vram_size = (uint64_t)mb << 20;


  int rc = icd_bar_open(d->pci, 1, 0, 0, &d->vram);
  if (rc != ICD_OK) return cfg_fail(d->pci, rc, "opening BAR1");


  icd_bar_t mmio;
  if ((rc = icd_bar_open(d->pci, 0, 0, 0, &mmio)) != ICD_OK) return cfg_fail(d->pci, rc, "re-opening BAR0");
  icd_bar_close(&d->mmio);
  d->mmio = mmio;
  d->large_bar = d->vram.size >= d->vram_size;
  return 0;
}
int tinynv_dev_mmu_init(tinynv_dev_t *d) {
  if (!mmu_init(d)) return 0;
  tinynv_dev_open_failed(d);
  return -1;
}


int tinynv_dev_quiesce(tinynv_dev_t *d) {
  return d->pci ? icd_quiesce(d->pci) : ICD_BM_OFF;
}
