// The GPU is lost: classified once, from the cheapest evidence up, and latched (macuda 523fe40
// cuda-shim/libtinynv/src/lost.c, M2 of the 2026-11-18 DART panic analysis). See src/lost.c.
#ifndef ICUDA_LOST_H
#define ICUDA_LOST_H
#include "icuda_pci.h"

enum {
  ICD_LOST_NONE = 0,
  ICD_LOST_TRANSPORT = 1,   // the session is latched (macuda's "server lost"): no request reaches the card from here
  ICD_LOST_CARD,            // the session answers, but config space reads all ones: the function is off the bus
  ICD_LOST_WINDOW,          // config space answers, BAR0's NV_PMC_BOOT_0 reads all ones: decode cleared under it
};
typedef struct {
  _Atomic int kind;   // ICD_LOST_*, latched once (audit L3: it was a plain int read from the handler)
  icd_dev_t *dev;
  icd_bar_t *bar0;    // BAR0's window, for NV_PMC_BOOT_0 (offset 0); NULL: no window evidence
} icd_lost_t;

void icd_lost_init(icd_lost_t *l, icd_dev_t *d, icd_bar_t *bar0);
const char *icd_lost_name(int kind);
// a loss the session has already latched, at no cost (no bus operation); returns the kind now held
int icd_lost_note_transport(icd_lost_t *l, const char *found_by);
// An impossible value was read: find out why and latch it (macuda's tinynv_gpu_lose). b0_all_ones: the caller just
// read NV_PMC_BOOT_0 as all ones, so it is not read again. Returns the kind held (0: not lost).
int icd_lost_classify(icd_lost_t *l, const char *found_by, int b0_all_ones);
// For a wait whose evidence is host memory (macuda's tinynv_gpu_probe): ICD_ELOST when lost, ICD_OK otherwise.
int icd_lost_probe(icd_lost_t *l, const char *found_by);
#endif
