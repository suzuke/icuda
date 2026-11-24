// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/dev.h.


#ifndef TINYNV_DEV_H
#define TINYNV_DEV_H
#include "nv_io.h"

typedef struct {
  icd_dev_t *pci;
  icd_bar_t mmio;
  icd_bar_t vram;
  uint32_t chip_id, architecture, implementation;
  char chip_name[16];
  char fw_name[16];
  int fmc_boot;
  int mmu_ver;
  uint32_t class_gpfifo, class_compute, class_dma_copy;
  int wpr2_was_up;
  int start_reset;
  int master_on;
  uint32_t wpr2_hi_now;


  int cfg_saved;
  uint32_t pcie_cap;
  unsigned windows_restored;
  double windows_restored_at;
  uint32_t cfg_cmd, cfg_bars[6];
  int large_bar;
  uint64_t vram_size;
} tinynv_dev_t;

int tinynv_dev_early_init(tinynv_dev_t *d, icd_dev_t *pci);


void tinynv_dev_open_failed(tinynv_dev_t *d);

int tinynv_dev_start_reset_rule(uint32_t wpr2, const char *start_reset, const char *unload, int chain_of_trust);

#define TINYNV_VRAM_MIN_MB 1024u
#define TINYNV_VRAM_MAX_MB (256u * 1024u)
int tinynv_dev_mmu_init(tinynv_dev_t *d);
int tinynv_dev_quiesce(tinynv_dev_t *d);
uint32_t tinynv_rd32(tinynv_dev_t *d, uint64_t off);


int tinynv_rd32_chk(tinynv_dev_t *d, uint64_t off, uint32_t *v, const char *what);
void tinynv_wr32(tinynv_dev_t *d, uint64_t off, uint32_t v);
int tinynv_wait_reg(tinynv_dev_t *d, uint64_t off, uint32_t mask, uint32_t want, int timeout_ms, const char *what);


int tinynv_dev_restore_decode(tinynv_dev_t *d);


int tinynv_dev_reset_cold(tinynv_dev_t *d);

int tinynv_dev_reset_cold_no_master(tinynv_dev_t *d);

int tinynv_dev_resume_master(tinynv_dev_t *d);


void tinynv_dev_link(tinynv_dev_t *d, unsigned *gen, unsigned *width);

#endif
