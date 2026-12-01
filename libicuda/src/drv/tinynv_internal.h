// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/internal.h.


#ifndef TINYNV_INTERNAL_H
#define TINYNV_INTERNAL_H
#include "tinynv.h"
#include "nv_io.h"
#include "../internal.h"


int tinynv_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void tinynv_note_cause(const void *dev, const char *why);


int tinynv_fail_xport(icd_dev_t *d, int rc, const char *what);

static inline uint32_t tinynv_cfg_peek(icd_dev_t *p, uint32_t off, uint32_t size) {
  uint32_t v = 0xffffffffu;
  (void)icd_cfg_rd(p, off, size, &v);
  return v;
}

static inline int tinynv_bar_info(icd_dev_t *p, int bar, uint64_t *base, uint64_t *size) {
  int rc = icd_bar_info(p, bar, base, size);
  return rc == ICD_OK ? 0 : tinynv_fail_xport(p, rc, "asking where a BAR is");
}


double tinynv_now_s(void);

void tinynv_note_host_write(const void *dst, size_t n, const char *what);

void tinynv_note_host_region(const void *base, size_t n, const char *what);

void tinynv_dump_host_writes(int sig);


int tinynv_is_faithful(void);


void tinynv_test_attach(icd_dev_t *pci);
void tinynv_test_exec(int booted, const char *poison);


extern int (*tinynv_module_unload_drain)(tinynv_module_t);
void tinynv_set_faithful(int on);


int tinynv_device_last_fault(tinynv_device_t d, uint64_t *va, uint32_t *type, uint32_t *access, uint32_t *sm_esr);

#endif
