// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/dev.h.
// Audit: docs/audit/C-bringup.md (dev.c).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// The GPU as the driver sees it before any firmware is running: registers, memory windows, and what kind of chip it is.
#ifndef TINYNV_DEV_H
#define TINYNV_DEV_H
#include "nv_io.h"

typedef struct {
  icd_dev_t *pci;
  icd_bar_t mmio;   // BAR0: registers
  icd_bar_t vram;   // BAR1: the window onto video memory, 256 MB on a small bar card
  uint32_t chip_id, architecture, implementation;
  char chip_name[16];   // GA102, GB202 and so on
  char fw_name[16];     // the firmware directory the boot images come from
  int fmc_boot;         // Blackwell and later: boot through the FSP chain of trust rather than the VBIOS
  int mmu_ver;          // page table generation, 2 or 3
  uint32_t class_gpfifo, class_compute, class_dma_copy; // the engine classes this architecture answers to
  int wpr2_was_up;      // firmware was already resident when we arrived, so the chip was reset
  int start_reset;      // the chip was reset on arrival: firmware resident, or (by default) any genuine zero read
  int master_on;        // this open asked for bus mastering (audit H2: from then on a failed open ends the session)
  uint32_t wpr2_hi_now; // the region register as last read before the falcon boot: on arrival, or again after the reset
  // What the card's config space said while it was known good, so the driver can put it back if it is cleared under a
  // running firmware. Taken on a live card only: reading these is six operations the recorded boot never made.
  int cfg_saved;
  uint32_t pcie_cap;         // offset of the PCI Express capability in config space, 0 if not found (live cards only)
  unsigned windows_restored; // how many times this open found its configuration cleared and put it back
  double windows_restored_at; // when the last of those was, so a wait can give up sooner than its full timeout
  uint32_t cfg_cmd, cfg_bars[6];
  int large_bar;        // the whole of video memory is cpu visible
  uint64_t vram_size;
} tinynv_dev_t;

int tinynv_dev_early_init(tinynv_dev_t *d, icd_dev_t *pci);
// Audit H2: an open that fails after it turned bus mastering on. The driver does not turn it off again (from a failed
// open nothing says the card is in a state where a config write is the right next step, and the owner outside does it
// for every session that ends): it latches the session LOST, which closes it, and icudad clears bus mastering on the
// disconnect. The driver's own error (tinynv_last_error) keeps the cause; the windows are dropped. Nothing on the device
// is touched. Before bus mastering was asked for, nothing needs ending and this does nothing. early_init and mmu_init
// call it on their own failures; a caller whose later step fails (gpu.c's open: tinynv_mm_init and after) calls it too.
void tinynv_dev_open_failed(tinynv_dev_t *d);
// Whether an open resets the card first; see dev.c. wpr2 is NV_PFB_PRI_MMU_WPR2_ADDR_HI as first read.
int tinynv_dev_start_reset_rule(uint32_t wpr2, const char *start_reset, const char *unload, int chain_of_trust);
// audit M2: the video memory sizes this driver accepts from the card's scratch register, in MB
#define TINYNV_VRAM_MIN_MB 1024u
#define TINYNV_VRAM_MAX_MB (256u * 1024u)
int tinynv_dev_mmu_init(tinynv_dev_t *d);
int tinynv_dev_quiesce(tinynv_dev_t *d);   // port: ICD_BM_OFF or ICD_BM_UNKNOWN (icd_quiesce)
uint32_t tinynv_rd32(tinynv_dev_t *d, uint64_t off);
// audit M7: a read whose value a success check depends on. 0 with *v, or -1 (the transport's reason, naming `what`)
// when the read was not made: a refused or lost read fills all ones, which passes "non-zero" and "bit set" tests.
int tinynv_rd32_chk(tinynv_dev_t *d, uint64_t off, uint32_t *v, const char *what);
void tinynv_wr32(tinynv_dev_t *d, uint64_t off, uint32_t v);
int tinynv_wait_reg(tinynv_dev_t *d, uint64_t off, uint32_t mask, uint32_t want, int timeout_ms, const char *what);
// Put the address windows and the command register back if they have been cleared under us. Returns 1 if it had to,
// 0 if nothing was cleared, -1 (tinynv_last_error) if a config access failed or the restore did not take.
int tinynv_dev_restore_decode(tinynv_dev_t *d);
// Reset the function through the backend and bring it back cold: configuration restored from the snapshot taken at
// open, boot firmware waited for, write-protected region confirmed down. What a boot that did not finish is undone with.
int tinynv_dev_reset_cold(tinynv_dev_t *d);
// As above, but keep PCI bus mastering verified off before and after reset.
int tinynv_dev_reset_cold_no_master(tinynv_dev_t *d);
// Re-enable bus mastering after a cold reset and after all prior boot DMA mappings have been released.
int tinynv_dev_resume_master(tinynv_dev_t *d);
// The link as config space reports it: generation (1..5, 0 when unknown) and lane count. Cheap, and the one number
// that says whether the card is on the link it was enumerated on or on the one it fell back to.
void tinynv_dev_link(tinynv_dev_t *d, unsigned *gen, unsigned *width);

#endif
