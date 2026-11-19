// Ported from macuda 523fe40 cuda-shim/libtinynv/src/lost.c. The classification is kept as it was (audit: "sound"):
//   transport lost  the session has latched (macuda: the server is gone): no read has reached the card since
//   card lost       the session answers, but config space reads all ones: the function is not on the bus
//   window lost     config space answers, but BAR0's NV_PMC_BOOT_0 reads all ones: decode was cleared under it
// Only a live backend is asked anything; on replay and the null device the only evidence is the session's latch.
// The audit's fixes:
//   M1  nothing slow comes before the clear. There is no in-process rescue any more: on a transport loss the backend
//       has already shut the session down (its latch runs the disconnect before it logs), so the owner (icudad)
//       clears bus mastering at once; the line here is bounded (icd_say) and nothing is fsynced before it.
//   L3  the kind is a lock-free atomic, latched by compare-and-swap.
//   L4  a lost card or window latches with the connection still working: bus mastering is cleared at the latch
//       (nothing more will be submitted), not left for the teardown.
// The emergency bus-master clear (macuda's tinynv_gpu_rescue, tinynv-bmclear) is gone from this process: recovery
// belongs to the session's owner (design.zh-TW.md, decided 1).
#include "../include/icuda_lost.h"
#include "internal.h"

#define NV_PMC_BOOT_0 0x0

const char *icd_lost_name(int k) {
  return k == ICD_LOST_TRANSPORT ? "the session to the card is lost" : k == ICD_LOST_CARD ? "the card is off the bus"
       : k == ICD_LOST_WINDOW ? "the card's BAR window is lost" : "not lost";
}

void icd_lost_init(icd_lost_t *l, icd_dev_t *d, icd_bar_t *bar0) {
  atomic_init(&l->kind, ICD_LOST_NONE);
  l->dev = d;
  l->bar0 = bar0;
}

static int session_down(icd_lost_t *l) { return icd_state(l->dev, NULL, 0) != ICD_ST_OK; }

static int latch(icd_lost_t *l, int kind, const char *found_by) {
  int exp = ICD_LOST_NONE;
  if (!kind || !atomic_compare_exchange_strong(&l->kind, &exp, kind)) return atomic_load(&l->kind);
  if (kind == ICD_LOST_TRANSPORT) {
    char why[200];
    icd_state(l->dev, why, sizeof(why));
    icd_say("GPU LOST: %s (found by %s: %s). Nothing more is staged or announced and every wait fails at once; nothing in "
            "this process can reach the card, and its owner (icudad) clears bus mastering as the session ends",
            icd_lost_name(kind), found_by, why);
    return kind;
  }
  // L4: the connection still works, so bus mastering is cleared now, read back, and said
  int bm = icd_quiesce(l->dev);
  icd_say("GPU LOST: %s (found by %s). Nothing more is staged or announced and every wait fails at once; bus mastering "
          "cleared at the latch: %s", icd_lost_name(kind), found_by,
          bm == ICD_BM_OFF ? "read back off" : "NOT confirmed (the session's end leaves it to its owner)");
  return kind;
}

int icd_lost_note_transport(icd_lost_t *l, const char *found_by) {
  int k = atomic_load(&l->kind);
  if (!k && session_down(l)) k = latch(l, ICD_LOST_TRANSPORT, found_by);
  return k;
}

int icd_lost_classify(icd_lost_t *l, const char *found_by, int b0_all_ones) {
  int k = atomic_load(&l->kind);
  if (k) return k;
  if (session_down(l)) return latch(l, ICD_LOST_TRANSPORT, found_by);
  if (!l->dev || !(l->dev->caps & ICD_CAP_LIVE)) return 0;
  if (!b0_all_ones) {
    uint32_t b0 = 0xffffffffu;
    if (l->bar0) icd_rd32(l->bar0, NV_PMC_BOOT_0, &b0);
    if (session_down(l)) return latch(l, ICD_LOST_TRANSPORT, found_by);
    if (b0 != 0xffffffffu) return 0;   // BAR0 answers: whatever read all ones, the card is reachable
  }
  // config space only now, after BAR0 has read all ones: one read on a path already failing, never a poll
  uint32_t vid = 0xffffffffu;
  icd_cfg_rd(l->dev, 0x00, 2, &vid);
  if (session_down(l)) return latch(l, ICD_LOST_TRANSPORT, found_by);
  return latch(l, (vid & 0xffff) == 0xffff ? ICD_LOST_CARD : ICD_LOST_WINDOW, found_by);
}

int icd_lost_probe(icd_lost_t *l, const char *found_by) {
  if (atomic_load(&l->kind) || icd_lost_note_transport(l, found_by)) return ICD_ELOST;
  if (!l->dev || !(l->dev->caps & ICD_CAP_LIVE)) return ICD_OK;
  // a wait spinning on host memory touches no socket, so nothing would notice a dead session: this read does
  uint32_t b0 = 0xffffffffu;
  if (l->bar0) icd_rd32(l->bar0, NV_PMC_BOOT_0, &b0);
  if (b0 != 0xffffffffu && !session_down(l)) return ICD_OK;
  return icd_lost_classify(l, found_by, !session_down(l)) ? ICD_ELOST : ICD_OK;
}
