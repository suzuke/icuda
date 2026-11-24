// Written for module D (D-H4, port-status gpu.c:149)
#include "gpu.h"
#include "gsp.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static tinynv_gpu_t g;
static void open_gpu(void) {
  memset(&g, 0, sizeof g);
  icd_dev_t *d;
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK || icd_bar_open(d, 0, 0, 0, &g.dev.mmio) != ICD_OK) {
    printf("null device: %s\n", icd_last_error());
    exit(2);
  }
  g.dev.pci = d;
  icd_lost_init(&g.lost, d, &g.dev.mmio);
  g.flcn.gpu = &g;
  g.gsp.gpu = &g;
}

int main(void) {
  {
    open_gpu();
    int rc = tinynv_gpu_close(&g);
    CHECK(rc == ICD_BM_OFF, "control: close returned %d: %s", rc, tinynv_last_error());
    icd_close(g.dev.pci);
  }
  {
    open_gpu();
    g.gsp.up = 1;
    atomic_store(&g.lost.kind, 1);
    int rc = tinynv_gpu_close(&g);
    CHECK(rc != 0, "lost: the close returned 0 although the firmware was never told to unload");
    CHECK(rc == 0 || strstr(tinynv_last_error(), "not unloaded"), "lost: the failure does not say so: %s", tinynv_last_error());
    icd_close(g.dev.pci);
  }
  printf(fails ? "%d of %d checks failed\n" : "gpu close: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
