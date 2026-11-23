// The real decision code on the null backend; reset is a seam so no firmware or hardware is needed.
#define ICUDA_COLD_TEST
#define tinynv_dev_reset_cold_no_master fake_reset
#include "../icudad/cold.c"
#undef tinynv_dev_reset_cold_no_master
#include <sys/socket.h>
#include <sys/un.h>

static int reset_count, reset_mode;
int fake_reset(tinynv_dev_t *d) {
  reset_count++;
  if (reset_mode == 1) { (void)icd_wr32(&d->mmio, NV_PFB_PRI_MMU_WPR2_ADDR_HI, 0); return -1; }
  if (reset_mode == 2) return 0; // bogus success: region still up
  return icd_wr32(&d->mmio, NV_PFB_PRI_MMU_WPR2_ADDR_HI, 0) == ICD_OK ? 0 : -1;
}
static int run_device(uint32_t initial, int mode, uint32_t cmd, int expected, int nreset) {
  icd_dev_t *pci = NULL; icd_bar_t bar;
  if (icd_open_null(0, &pci) != ICD_OK) return 0;
  int ok = icd_bar_open(pci, 0, 0, 0, &bar) == ICD_OK &&
           icd_wr32(&bar, NV_PMC_BOOT_0, 0x170000a1) == ICD_OK &&
           icd_wr32(&bar, NV_PMC_BOOT_42, 0x17000000) == ICD_OK &&
           icd_wr32(&bar, NV_PFB_PRI_MMU_WPR2_ADDR_HI, initial) == ICD_OK &&
           icd_cfg_wr(pci, PCI_COMMAND, 2, cmd) == ICD_OK;
  icd_bar_close(&bar);
  reset_count = 0; reset_mode = mode;
  int rc = ok ? cold_device(pci) : -1;
  ok = ok && rc == expected && reset_count == nreset;
  icd_close(pci);
  return ok;
}
int main(void) {
  int pass[9] = {0};
  pass[0] = run_device(0, 0, PCI_MEMORY, 0, 0);
  pass[1] = run_device(0x1234, 0, PCI_MEMORY, 0, 1);
  pass[2] = run_device(0xffffffffu, 0, PCI_MEMORY, 1, 0);
  pass[3] = run_device(0x1234, 1, PCI_MEMORY, 1, 1);
  pass[4] = run_device(0x1234, 2, PCI_MEMORY, 1, 1);
  pass[5] = run_device(0x1234, 0, PCI_MEMORY | PCI_MASTER, 1, 0);
  pass[6] = run_device(0, 0, 0, 0, 0);
  int fd[2]; icd_dev_t *pci = NULL;
  if (!socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) {
    pass[7] = icd_open_tinygpu_socketpair(fd[0], &pci) == ICD_OK;
    if (pci) icd_close(pci);
    close(fd[0]); close(fd[1]);
  }
  char dir[] = "/tmp/icuda-cold-pair.XXXXXX";
  if (mkdtemp(dir)) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/sock", dir);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener >= 0 && client >= 0 && !bind(listener, (struct sockaddr *)&a, sizeof(a)) && !listen(listener, 1) &&
        !connect(client, (struct sockaddr *)&a, sizeof(a))) {
      pci = NULL;
      pass[8] = icd_open_tinygpu_socketpair(client, &pci) == ICD_EINVAL && !pci;
      if (pci) icd_close(pci);
    }
    if (listener >= 0) close(listener);
    if (client >= 0) close(client);
    unlink(a.sun_path); rmdir(dir);
  }
  int failed = 0;
  const char *names[] = {"cold skips reset", "resident resets", "all ones refused", "reset failure refused",
                         "verify readback", "master on refused", "decode enabled", "private socketpair", "named peer refused"};
  for (int i = 0; i < 9; i++) if (!pass[i]) { printf("FAIL: %s\n", names[i]); failed++; }
  printf("cold-test: 9 checks run, %d failed\n", failed);
  return failed != 0;
}
