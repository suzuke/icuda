// The driver's view of the transport: macuda's register accessors (nv_rd32, nv_wr32, nv_rd_block, nv_wr_block) as thin
// wrappers over libicuda/include/icuda_pci.h. Written for the port (phase 1b skeleton); it replaces macuda 4dfe821
// cuda-shim/libtinynv/include/tinynv_pci.h for the driver, whose reshaping is audited in
// docs/audit/A-B-transport-teardown.md ("Interface recommendation").
//
// "Keep the void style; the latch is the contract" (libicuda/docs/transport.md): a failed access latches the session
// (ICD_ST_LOST or ICD_ST_MISUSE) and a failed read reads all ones, so the ~190 accessor sites do not each check. Sites
// whose value ends a loop or a wait test icd_state (nv_dead) beside the value.
#ifndef TINYNV_NV_IO_H
#define TINYNV_NV_IO_H
#include "../../include/icuda_pci.h"
#include "../../include/icuda_lost.h"
#include <stdio.h>

static inline uint32_t nv_rd32(icd_bar_t *m, uint64_t off) {
  uint32_t v = 0xffffffffu;
  (void)icd_rd32(m, off, &v);
  return v;
}
static inline void nv_wr32(icd_bar_t *m, uint64_t off, uint32_t v) { (void)icd_wr32(m, off, v); }
static inline void nv_rd_block(icd_bar_t *m, uint64_t off, void *dst, size_t n) { (void)icd_rd(m, off, dst, n); }
static inline void nv_wr_block(icd_bar_t *m, uint64_t off, const void *src, size_t n) { (void)icd_wr(m, off, src, n); }
// macuda's `pci->live`: a real device, which can be reset and whose firmware can be told to unload
static inline int nv_live(const icd_dev_t *p) { return p && (p->caps & ICD_CAP_LIVE); }
// the session is latched (or this process may not touch it): what a poll loop tests beside its value. No session at
// all (a test's hand-built device) is not dead, as macuda's transport_dead(NULL) was not
static inline int nv_dead(icd_dev_t *p) { return p && icd_state(p, NULL, 0) != ICD_ST_OK; }
#endif
