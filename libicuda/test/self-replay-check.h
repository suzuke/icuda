#ifndef ICUDA_SELF_REPLAY_CHECK_H
#define ICUDA_SELF_REPLAY_CHECK_H
#include "../include/icuda_replay.h"
#include <string.h>

/* This legacy recording predates timed-read tags. Its four exceptions were inspected against the pinned trace: each is
 * a PCI_COMMAND read between GSP queue polls. Never infer that an arbitrary repeated config read was timed. Other
 * recordings fail closed if they skip anything until their own evidence is reviewed. */
static int icd_self_replay_skips_valid(const icd_replay_stats_t *s, const char *fingerprint) {
  static const int timed_lines[] = {2173, 2177, 2188, 2638};
  static const char pinned[] = "d1777a9ea82b2a567a7a5a541aa9e0533b500e30057f4cfc2cee9bd7769a9035";
  if (s->nforgiven > sizeof(s->forgiven) / sizeof(s->forgiven[0])) return 0;
  if (s->skipped != s->nforgiven) return 0;
  if (s->nforgiven && (!fingerprint || strcmp(fingerprint, pinned))) return 0;
  for (size_t i = 0; i < s->nforgiven; i++) {
    int allowed = 0;
    for (size_t j = 0; j < sizeof(timed_lines) / sizeof(timed_lines[0]); j++)
      if (s->forgiven[i] == timed_lines[j]) allowed = 1;
    if (!allowed || s->forgiven_res[i] != -1 || s->forgiven_off[i] != 4 || s->forgiven_is_bar_query[i]) return 0;
  }
  return 1;
}
#endif
