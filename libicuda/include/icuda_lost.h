

// The GPU is lost: classified once, from the cheapest evidence up, and latched (macuda 523fe40
// cuda-shim/libtinynv/src/lost.c, M2 of the 2026-11-18 DART panic analysis). See src/lost.c.
#ifndef ICUDA_LOST_H
#define ICUDA_LOST_H
#include "icuda_pci.h"

enum {
  ICD_LOST_NONE = 0,
  ICD_LOST_TRANSPORT = 1,
  ICD_LOST_CARD,
  ICD_LOST_WINDOW,
};
typedef struct {
  _Atomic int kind;
  icd_dev_t *dev;
  icd_bar_t *bar0;
} icd_lost_t;

void icd_lost_init(icd_lost_t *l, icd_dev_t *d, icd_bar_t *bar0);
const char *icd_lost_name(int kind);

int icd_lost_note_transport(icd_lost_t *l, const char *found_by);


int icd_lost_classify(icd_lost_t *l, const char *found_by, int b0_all_ones);

int icd_lost_probe(icd_lost_t *l, const char *found_by);
#endif
