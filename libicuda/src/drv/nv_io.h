


// The driver's view of the transport: macuda's register accessors (nv_rd32, nv_wr32, nv_rd_block, nv_wr_block) as thin
// wrappers over libicuda/include/icuda_pci.h. Written for the port (phase 1b skeleton); it replaces macuda 4dfe821
// cuda-shim/libtinynv/include/tinynv_pci.h for the driver, whose reshaping is audited in
// docs/audit/A-B-transport-teardown.md ("Interface recommendation").
#ifndef TINYNV_NV_IO_H
#define TINYNV_NV_IO_H
#include "../../include/icuda_pci.h"
#include "../../include/icuda_lost.h"
#include <stdio.h>


void tinynv_io_fail(icd_bar_t *m, int rc, int pre, const char *op, uint64_t off, size_t n);
static inline int nv_pre(const icd_bar_t *m) { return m->dev ? atomic_load_explicit(&m->dev->state, memory_order_relaxed) : 0; }

static inline uint32_t nv_rd32(icd_bar_t *m, uint64_t off) {
  uint32_t v = 0xffffffffu;
  int pre = nv_pre(m), rc = icd_rd32(m, off, &v);
  if (rc != ICD_OK) tinynv_io_fail(m, rc, pre, "read", off, 4);
  return v;
}
static inline void nv_wr32(icd_bar_t *m, uint64_t off, uint32_t v) {
  int pre = nv_pre(m), rc = icd_wr32(m, off, v);
  if (rc != ICD_OK) tinynv_io_fail(m, rc, pre, "write", off, 4);
}
static inline void nv_rd_block(icd_bar_t *m, uint64_t off, void *dst, size_t n) {
  int pre = nv_pre(m), rc = icd_rd(m, off, dst, n);
  if (rc != ICD_OK) tinynv_io_fail(m, rc, pre, "read", off, n);
}
static inline void nv_wr_block(icd_bar_t *m, uint64_t off, const void *src, size_t n) {
  int pre = nv_pre(m), rc = icd_wr(m, off, src, n);
  if (rc != ICD_OK) tinynv_io_fail(m, rc, pre, "write", off, n);
}

static inline int nv_live(const icd_dev_t *p) { return p && (p->caps & ICD_CAP_LIVE); }


static inline int nv_dead(icd_dev_t *p) { return p && icd_state(p, NULL, 0) != ICD_ST_OK; }
#endif
