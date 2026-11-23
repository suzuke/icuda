// A private icudad client: detect a resident GSP and reset it to a verified cold state without booting GSP-RM.
#include "icuda_pci.h"
#include "tinynv.h"
#include "dev.h"
#include "nv_regs.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PCI_COMMAND 4
#define PCI_MEMORY 2u
#define PCI_MASTER 4u

// This owns no DMA. Even when it fails after a write, icudad drains and verifies its own clear on client end.
static int cold_device(icd_dev_t *pci) {
  tinynv_dev_t d = {0};
  uint32_t cmd, vd, v, chip, wpr, boot;
  int ret = 1;
  d.pci = pci;
  if (icd_cfg_rd(pci, 0, 4, &vd) != ICD_OK || (vd & 0xffffu) != 0x10de ||
      icd_cfg_rd(pci, PCI_COMMAND, 2, &cmd) != ICD_OK || cmd == 0xffffu || (cmd & PCI_MASTER)) {
    fprintf(stderr, "icuda-cold: invalid device or bus master not verified off: %s\n", icd_last_error());
    return 1;
  }
  if (!(cmd & PCI_MEMORY)) {
    if (icd_cfg_wr(pci, PCI_COMMAND, 2, cmd | PCI_MEMORY) != ICD_OK ||
        icd_cfg_rd(pci, PCI_COMMAND, 2, &v) != ICD_OK || (v & (PCI_MEMORY | PCI_MASTER)) != PCI_MEMORY) {
      fprintf(stderr, "icuda-cold: cannot enable and verify memory decode with bus master off: %s\n", icd_last_error());
      return 1;
    }
    cmd = v;
  }
  if (icd_bar_open(pci, 0, 0, 0, &d.mmio) != ICD_OK) {
    fprintf(stderr, "icuda-cold: cannot open BAR0: %s\n", icd_last_error());
    return 1;
  }
  if (icd_rd32(&d.mmio, NV_PMC_BOOT_0, &chip) != ICD_OK || !chip || chip == 0xffffffffu ||
      icd_rd32(&d.mmio, NV_PFB_PRI_MMU_WPR2_ADDR_HI, &wpr) != ICD_OK || wpr == 0xffffffffu) {
    fprintf(stderr, "icuda-cold: chip or firmware state unreadable; cold not verified: %s\n", icd_last_error());
    goto done;
  }
  if (!wpr) { fprintf(stderr, "icuda-cold: firmware region already down; card cold, no boot or reset\n"); ret = 0; goto done; }
  if (icd_rd32(&d.mmio, NV_PMC_BOOT_42, &boot) != ICD_OK || boot == 0xffffffffu) {
    fprintf(stderr, "icuda-cold: architecture unreadable; cold not verified\n"); goto done;
  }
  d.architecture = (boot >> NV_PMC_BOOT_42_ARCHITECTURE_LO) & 0x3fu;
  if (d.architecture != 0x17 && d.architecture != 0x19 && d.architecture != 0x1b) {
    fprintf(stderr, "icuda-cold: unsupported architecture %#x; cold not verified\n", d.architecture); goto done;
  }
  d.fmc_boot = d.architecture >= 0x1a;
  d.cfg_cmd = cmd;
  for (int i = 0; i < 6; i++) if (icd_cfg_rd(pci, 0x10 + 4 * i, 4, &d.cfg_bars[i]) != ICD_OK) {
    fprintf(stderr, "icuda-cold: config snapshot failed: %s\n", icd_last_error()); goto done;
  }
  d.cfg_saved = 1;
  fprintf(stderr, "icuda-cold: firmware resident (%#x); resetting without booting GSP-RM\n", wpr);
  if (tinynv_dev_reset_cold_no_master(&d)) { fprintf(stderr, "icuda-cold: reset failed: %s\n", tinynv_last_error()); goto done; }
  // Do not trust a successful reset alone: require the final observable region read too.
  if (icd_rd32(&d.mmio, NV_PFB_PRI_MMU_WPR2_ADDR_HI, &wpr) != ICD_OK || wpr != 0) {
    fprintf(stderr, "icuda-cold: post-reset region %#x, cold not verified\n", wpr); goto done;
  }
  fprintf(stderr, "icuda-cold: firmware region read back zero; card cold\n");
  ret = 0;
done:
  icd_bar_close(&d.mmio);
  return ret;
}

#ifndef ICUDA_COLD_TEST
int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "--fd")) { fprintf(stderr, "usage: icuda-cold --fd PRIVATE_SOCKETPAIR_FD\n"); return 2; }
  char *end;
  errno = 0;
  long n = strtol(argv[2], &end, 10);
  if (errno || *end || n < 3 || n > 1048576) { fprintf(stderr, "icuda-cold: invalid private channel\n"); return 2; }
  alarm(90); // standalone bound; icudad imposes its own shorter hard bound and always clears afterwards
  icd_dev_t *pci = NULL;
  if (icd_open_tinygpu_socketpair((int)n, &pci) != ICD_OK) {
    fprintf(stderr, "icuda-cold: private channel: %s\n", icd_last_error()); return 1;
  }
  close((int)n);
  int ret = cold_device(pci);
  icd_close(pci);
  return ret;
}
#endif
