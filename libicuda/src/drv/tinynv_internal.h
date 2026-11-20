// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/internal.h.
// Audit: none (no audit read this file; not reviewed: listed in libicuda/docs/port-status.md).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// Shared plumbing for the driver's own translation units. Not installed; the public headers are include/tinynv*.h.
#ifndef TINYNV_INTERNAL_H
#define TINYNV_INTERNAL_H
#include "tinynv.h"
#include "nv_io.h"
#include "../internal.h"   // port: libicuda's own plumbing (icd_say)

// records the message and returns -1, so a failing path reads `return tinynv_fail("bar %d is too small", bar);`
int tinynv_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// The session's first failure, noted on this thread (err.c): every later tinynv_fail message carries it
void tinynv_note_cause(const void *dev, const char *why);
// port: a transport op's failure (an ICD_* status from icuda_pci.h) recorded as the driver's error, with the session's
// first cause when it is latched; returns -1 like tinynv_fail
int tinynv_fail_xport(icd_dev_t *d, int rc, const char *what);
// port: a config read whose value is only reported (a failure reads all ones, as macuda's did)
static inline uint32_t tinynv_cfg_peek(icd_dev_t *p, uint32_t off, uint32_t size) {
  uint32_t v = 0xffffffffu;
  (void)icd_cfg_rd(p, off, size, &v);
  return v;
}
// port: macuda's `pci->bar_info(...)` returning 0 or -1, the reason recorded
static inline int tinynv_bar_info(icd_dev_t *p, int bar, uint64_t *base, uint64_t *size) {
  int rc = icd_bar_info(p, bar, base, size);
  return rc == ICD_OK ? 0 : tinynv_fail_xport(p, rc, "asking where a BAR is");
}

// monotonic seconds, for the wait loops. one definition, because three copies is three chances to get a deadline wrong
double tinynv_now_s(void);
// Remember a host span this driver is about to write, so a later crash can say whether we wrote the faulting address.
void tinynv_note_host_write(const void *dst, size_t n, const char *what);
// A buffer this driver writes into for the life of the device, recorded once instead of on every write.
void tinynv_note_host_region(const void *base, size_t n, const char *what);
// Write every recorded span to a file and name it on stderr. Called from the crash handler; exposed for its test.
void tinynv_dump_host_writes(int sig);

// Mirror every read the oracle makes, including the ones whose answers this driver already holds.
//
// Those reads are skipped by default because each is a bus round trip on a path every mapping takes, and the replay
// proves the values are already held. But a skipped read is a debt rather than a pass: it puts this driver one operation
// ahead of the recording, which is harmless until something downstream depends on position. So the debt is switchable.
// Faithful mode reproduces the recording operation for operation with nothing forgiven, and is what the first hardware
// runs use, so the first time the card sees this driver it sees a sequence it has already accepted. (Session A's
// suggestion, 2026-09-14.)
int tinynv_is_faithful(void);

// Tests only (test_shim_api.c): make the public API's one device a card on the session `pci`, as tinynv_init does
// when TINYNV_SOCKET opens, without booting anything; NULL makes it the null device again. A test's mock icd_dev_t
// then stands where the card would, so the card-side answers that need no boot (a NULL stream refused, the lost latch)
// can be held without one.
void tinynv_test_attach(icd_dev_t *pci);

// The drain tinynv_module_unload refuses on (tinynv.c): tests only - see the comment there.
extern int (*tinynv_module_unload_drain)(tinynv_module_t);
void tinynv_set_faithful(int on);

// What the last fault was, for a caller holding only a device handle. Declared here rather than in the public header
// because it is not part of the shim's contract: it exists so a test can assert that a fault report said the right
// thing, rather than that it said something. Returns 1 for an mmu fault (and fills va, type and access), 2 for an SM
// error with no mmu fault (and fills sm_esr), 0 for neither. Any out parameter may be NULL.
int tinynv_device_last_fault(tinynv_device_t d, uint64_t *va, uint32_t *type, uint32_t *access, uint32_t *sm_esr);

#endif
