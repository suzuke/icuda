// The replay backend's own API (macuda 523fe40 cuda-shim/libtinynv/include/tinynv_pci.h:122-194, renamed). Every
// call checks that the device IS a replay (audit L13: macuda cast any backend's context to its replay struct).
#ifndef ICUDA_REPLAY_H
#define ICUDA_REPLAY_H
#include "icuda_pci.h"
#include <stdio.h>

// the bounds a trace is parsed within (audit L13)
#define ICD_REPLAY_MAX_OPS (1u << 24)        // operations in one trace
#define ICD_REPLAY_MAX_LINE 65536            // bytes of one line kept; a longer one keeps only its whole leading fields
#define ICD_REPLAY_MAX_COUNT 1000000         // "x<N>": how many times a coalesced poll serves its bytes
#define ICD_REPLAY_MAX_RES 65535             // a resource id: bar:<n> / mem:<n>
#define ICD_REPLAY_MAX_WINDOW 1000000        // TINYNV_REPLAY_WINDOW
#define ICD_REPLAY_DEFAULT_WINDOW 256

typedef struct {
  size_t total, consumed, skipped, skipped_writes, divergences, cursor, ops_done, ngaps, gap_ops;
  size_t forgiven_readbacks;
  int submission_recorded;
  int forgiven[64], forgiven_res[64];
  uint64_t forgiven_off[64];
  unsigned char forgiven_is_bar_query[64];
  size_t nforgiven;
  const char *first;
  size_t nexpect, expected_diffs;
  int expect_line[8];
  const char *expect_why[8];
  unsigned char expect_hit[8];
  // last, so the layout before it is the one a test built against an older libicuda (red_prev.sh) reads
  size_t timed_held;   // timed config reads (icd_cfg_rd_timed) answered from the value held, nothing recorded consumed
} icd_replay_stats_t;

// 0 declared; 1 that line is not a write of this trace; -1 no room, or not a replay
int icd_replay_expect_write(icd_dev_t *d, int line, const char *why);
// the books always balance: cursor == ops_done + skipped + gap_ops; a failure is a divergence. -1: not a replay
int icd_replay_stats(icd_dev_t *d, icd_replay_stats_t *s);
int icd_replay_gap(icd_dev_t *d, int first, int last, const char *why);
int icd_replay_selftest(const char *prefix, FILE *report);
int icd_replay_forgiven_table(icd_dev_t *d, FILE *out);
void icd_replay_break_books_for_test(icd_dev_t *d);
// (macuda's tinynv_replay_fingerprint needs sha256.c, module C: it comes with that module)
#endif
