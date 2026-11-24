


#ifndef ICUDA_RECORD_H
#define ICUDA_RECORD_H
#include "icuda_pci.h"


int icd_record_start(icd_dev_t *d, const char *prefix, const char *note);


int icd_record_finish(void);

int icd_record_active(void);
const char *icd_record_stopped_why(void);
#endif
