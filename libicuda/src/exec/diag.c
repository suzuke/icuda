// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: diagnostics and knobs: the profile, kprof, refill instrumentation, the postmortem, keep-alive, and the environment
// knobs.
#include "exec_internal.h"

const char *const exi_prof_name[8] = {"a launch, all of it", "a flush, all of it",
                                         "  of which pushing the shadow across",
                                         "  of which submitting (ring, pointer, doorbell)",
                                         "  of which asking about faults",
                                         "  of which announcing (the fence read, the doorbells)",
                                         "waiting at a synchronisation, every call",
                                         "  of which actually stood still for the engine"};

// TINYNV_KERNEL_PROFILE: one row per kernel instantiation, found by the descriptor's address. Resolved at the launch
// rather than at the harvest: a module can be unloaded between the two, and the name is copied while it is there.
int32_t exi_kprof_row(tinynv_exec_t *ex, const tinynv_kernel_desc_t *k) {
  uint64_t h = (uint64_t)(uintptr_t)k * 11400714819323198485ull;
  for (uint32_t i = (uint32_t)(h >> 40) % TINYNV_KPROF_INDEX;; i = (i + 1) % TINYNV_KPROF_INDEX) {
    int32_t r = ex->kindex[i];
    if (r < 0) {
      if (ex->nkrow >= TINYNV_KPROF_ROWS) return -1;   // the table is four times the rows, so it never fills first
      r = ex->nkrow++;
      ex->krow[r].key = k;
      tinynv_kernel_short_name(k->name ? k->name : "?", ex->krow[r].name, sizeof(ex->krow[r].name));
      ex->kindex[i] = r;
      return r;
    }
    if (ex->krow[r].key == k) return r;
  }
}

// Read every slot the timeline has passed, in order, and attribute the interval since the previous stamp. `reached`
// is the compute queue's value. A chain's tail is read only once a LATER value has been seen (window_end 2, the final
// harvest at teardown, reads everything): its stamp is a command-stream release that follows the timeline release,
// so the timeline can be at the tail's value a moment before the tail's stamp has landed. Every other stamp was
// issued by the engine before the tail's timeline release and lands before it, in channel order.
//
// Windows are the host's waits that retired stamped work - one a token on a decode - and the first kprof_skip of
// them are read but not counted, so the load, the prompt and the warm-up do not sit in a mean that is meant to be a
// steady token. An interval is refused when the stamp before it is missing or a launch between went unstamped
// (kskipped), when the clock went backwards (kbackwards), or when it is over 100 ms and so not one kernel.
void exi_kprof_harvest(tinynv_exec_t *ex, uint64_t reached, int window_end) {
  int final = window_end == 2, took = 0;
  int counted = ex->kwindows >= (uint64_t)ex->kprof_skip;
  while (ex->kharvest != ex->kwrite) {
    tinynv_kprof_slot_t *s = &ex->kslot[ex->kharvest];
    if (s->at > reached || (s->at == reached && s->tail && !final)) break;
    uint64_t rep[2] = {0, 0};
    nv_rd_block(&ex->kring.dma.view, (uint64_t)ex->kharvest * 16, rep, sizeof(rep));
    ex->kharvest = (ex->kharvest + 1) % TINYNV_KPROF_SLOTS;
    took++;
    // The payload is the launch's own timeline value, so a slot from a previous lap or one not yet written cannot
    // pass as this launch's stamp.
    if (rep[0] != s->at || !rep[1]) { ex->kmissing++; ex->kprev_valid = 0; continue; }
    if (ex->kprev_valid && !s->broken) {
      if (rep[1] <= ex->kprev_clock) ex->kbackwards++;
      else if (counted) {
        uint64_t dt = rep[1] - ex->kprev_clock;
        if (dt >= 100000000ull) ex->kskipped++;
        else if (s->boundary) { ex->kboundary_ns += dt; ex->kboundary_n++; }
        else {
          ex->kattr_ns += dt; ex->kattr_n++;
          if (s->first) { ex->kfirst_n++; ex->kfirst_ns += dt; }
          if (dt >= TINYNV_KPROF_LONG_NS) {
            ex->klong_n[s->first ? 1 : 0]++;
            ex->klong_ns[s->first ? 1 : 0] += dt;
            // Kept sorted, longest first; the shortest of the eight falls off.
            int t = TINYNV_KPROF_TOP - 1;
            if (dt > ex->ktop[t].ns) {
              for (; t > 0 && dt > ex->ktop[t - 1].ns; t--) ex->ktop[t] = ex->ktop[t - 1];
              ex->ktop[t].ns = dt; ex->ktop[t].row = s->row; ex->ktop[t].first = s->first;
            }
          }
          if (s->row >= 0) {
            tinynv_kprof_row_t *r = &ex->krow[s->row];
            r->n++; r->ns += dt;
            if (dt > r->max_ns) r->max_ns = dt;
          } else { ex->kunnamed_ns += dt; ex->kunnamed_n++; }
        }
      }
    } else if (ex->kprev_valid) ex->kskipped++;
    if (counted) ex->kstamped++;
    ex->kprev_clock = rep[1];
    ex->kprev_valid = 1;
  }
  if (window_end == 1 && took) ex->kwindows++;
}

static int kprof_cmp(const void *a, const void *b) {
  const tinynv_kprof_row_t *x = a, *y = b;
  return x->ns < y->ns ? 1 : x->ns > y->ns ? -1 : 0;
}

// The report: per window, by instantiation and then with instantiations merged under the function's name. Every
// number is divided by the windows counted, so "us/window" on a decode is microseconds per token.
void exi_kprof_report(tinynv_exec_t *ex) {
  uint64_t W = ex->kwindows > (uint64_t)ex->kprof_skip ? ex->kwindows - (uint64_t)ex->kprof_skip : 0;
  fprintf(stderr, "libtinynv: kernel profile from the engine's clock: %llu windows counted (%llu seen, the first %d not "
                  "counted; a window is a host wait that retired work, one a token on a decode)\n",
          (unsigned long long)W, (unsigned long long)ex->kwindows, ex->kprof_skip);
  if (ex->kmissing || ex->klost || ex->kskipped || ex->kbackwards || ex->kunnamed_n)
    fprintf(stderr, "libtinynv:   %llu stamps missing (slot not written or from another lap), %llu launches unstamped (ring "
                    "full), %llu intervals refused, %llu clocks backwards, %llu intervals of kernels past the %d rows\n",
            (unsigned long long)ex->kmissing, (unsigned long long)ex->klost, (unsigned long long)ex->kskipped,
            (unsigned long long)ex->kbackwards, (unsigned long long)ex->kunnamed_n, TINYNV_KPROF_ROWS);
  if (!W || !ex->kattr_n) {
    fprintf(stderr, "libtinynv:   nothing counted: the run ended inside the windows not counted, or no stamp was read back\n");
    return;
  }
  double w = (double)W;
  fprintf(stderr, "libtinynv:   per window: %.1f launches stamped; %.1f us in kernels over %.1f intervals, each a kernel's own "
                  "time plus the dispatch gap\n"
                  "libtinynv:   before it (%.1f of them a chain's first, carrying the chain seam as well); %.1f us at the "
                  "boundary (engine idle, host\n"
                  "libtinynv:   turnaround and the first kernel; %.2f boundaries a window)\n",
          (double)ex->kstamped / w, (double)ex->kattr_ns / 1e3 / w, (double)ex->kattr_n / w, (double)ex->kfirst_n / w,
          (double)ex->kboundary_ns / 1e3 / w, (double)ex->kboundary_n / w);
  fprintf(stderr, "libtinynv:   the chain's first intervals total %.1f us a window (the seam: the engine waiting for the host's next "
                  "chain, plus that kernel);\n"
                  "libtinynv:   intervals of %llu us and more inside a token: %.2f a window totalling %.1f us at a chain's first launch, "
                  "%.2f totalling %.1f us inside a chain\n",
          (double)ex->kfirst_ns / 1e3 / w, (unsigned long long)(TINYNV_KPROF_LONG_NS / 1000), (double)ex->klong_n[1] / w,
          (double)ex->klong_ns[1] / 1e3 / w, (double)ex->klong_n[0] / w, (double)ex->klong_ns[0] / 1e3 / w);
  for (int t = 0; t < TINYNV_KPROF_TOP && ex->ktop[t].ns; t++)
    fprintf(stderr, "libtinynv:   %s%8.1f us  %s%s\n", t ? "                " : "the longest:    ", (double)ex->ktop[t].ns / 1e3,
            ex->ktop[t].row >= 0 ? ex->krow[ex->ktop[t].row].name : "(unnamed)", ex->ktop[t].first ? "  (a chain's first)" : "");
  int n = ex->nkrow;
  tinynv_kprof_row_t *rows = malloc((size_t)(n ? n : 1) * sizeof(*rows));
  if (!rows) return;
  memcpy(rows, ex->krow, (size_t)n * sizeof(*rows));
  qsort(rows, (size_t)n, sizeof(*rows), kprof_cmp);
  double total = (double)ex->kattr_ns;
  fprintf(stderr, "libtinynv:   %6s %10s %9s %9s %9s  %s\n", "share", "us/window", "n/window", "mean us", "max us",
          "kernel, by instantiation (top 40)");
  uint64_t rest_ns = 0, rest_n = 0; int rest = 0;
  for (int i = 0; i < n; i++) {
    if (!rows[i].n) continue;
    if (i < 40)
      fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9.2f %9.1f  %s\n", 100.0 * (double)rows[i].ns / total,
              (double)rows[i].ns / 1e3 / w, (double)rows[i].n / w, (double)rows[i].ns / 1e3 / (double)rows[i].n,
              (double)rows[i].max_ns / 1e3, rows[i].name);
    else { rest_ns += rows[i].ns; rest_n += rows[i].n; rest++; }
  }
  if (rest)
    fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9s %9s  the other %d instantiations\n", 100.0 * (double)rest_ns / total,
            (double)rest_ns / 1e3 / w, (double)rest_n / w, "", "", rest);
  // Merged under the function's name: the part of the short name before its template arguments.
  int nb = 0;
  for (int i = 0; i < n; i++) {
    if (!ex->krow[i].n) continue;
    char base[112];
    snprintf(base, sizeof(base), "%s", ex->krow[i].name);
    char *lt = strchr(base, '<');
    if (lt) *lt = 0;
    int j;
    for (j = 0; j < nb; j++) if (!strcmp(rows[j].name, base)) break;
    if (j == nb) { memset(&rows[nb], 0, sizeof(rows[nb])); snprintf(rows[nb].name, sizeof(rows[nb].name), "%s", base); nb++; }
    rows[j].n += ex->krow[i].n; rows[j].ns += ex->krow[i].ns;
    if (ex->krow[i].max_ns > rows[j].max_ns) rows[j].max_ns = ex->krow[i].max_ns;
  }
  qsort(rows, (size_t)nb, sizeof(*rows), kprof_cmp);
  fprintf(stderr, "libtinynv:   %6s %10s %9s %9s %9s  %s\n", "share", "us/window", "n/window", "mean us", "max us",
          "kernel, instantiations merged");
  for (int i = 0; i < nb && i < 32; i++)
    fprintf(stderr, "libtinynv:   %5.1f%% %10.1f %9.2f %9.2f %9.1f  %s\n", 100.0 * (double)rows[i].ns / total,
            (double)rows[i].ns / 1e3 / w, (double)rows[i].n / w, (double)rows[i].ns / 1e3 / (double)rows[i].n,
            (double)rows[i].max_ns / 1e3, rows[i].name);
  free(rows);
}

// A cheap checksum over a descriptor, so that "is it still what we wrote" can be asked at a stall. It does not need to
// be a good hash; it needs to notice a descriptor whose bytes have been handed to something else.
uint64_t exi_qmd_sum(const uint8_t *b) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < TINYNV_QMD_BYTES; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}

// POST-MORTEM, taken at a fault and never on the way: what is ACTUALLY in video memory where the engine reads its
// descriptors, against what the driver built (shadow) and what it believes is resident (last_delivered).
//
// The older check below reads the host mirror, which is only the copy engine's source: in delta mode the changes reach
// video memory as inline patches in the pushbuffer and the mirror is never updated, so it differs from what the engine
// read by construction. That makes "HAS CHANGED" there uninformative. This reads the memory the engine reads.
//
//   vram != shadow       delivery lost or reordered a write (or a flush still being built - its span is skipped)
//   vram != last_delivered   the delta baseline is a lie: a skipped byte that was never actually resident
//   shadow != last_delivered  expected only for the span being built
// and any 8-byte value within 2 MB of the faulting address is listed with its offset, which names the descriptor
// (and so the launch) that carried the bad pointer.
// Reads [off, off+n) of the descriptor region from video memory, a physical range at a time (the region is built from
// 2 MB chunks that need not be adjacent, so one read from ranges[0] is only right for the first chunk).
//
// Only through the processor's window onto video memory (BAR1, 256 MB on a small-BAR card), and the region need not be
// inside it: with descriptors delivered by the copy engine (the default) it is allocated without processor access and
// can sit anywhere. A read past the window is not a read of the region - the remote backend answers all ones, which
// used to be reported as a card that had stopped answering. So every range is checked first, and the answer is 0 when
// the whole span is readable and -1, having read nothing, when any of it lies outside; *outside gets the first such
// physical address.
static int rd_desc_region(tinynv_exec_t *ex, const tinynv_exec_region_t *rg, uint64_t off, uint8_t *dst, uint64_t n,
                          uint64_t *outside) {
  uint64_t win = ex->g->dev.vram.size;
  for (int pass = 0; pass < 2; pass++) {
    uint64_t base = 0, o = off, left = n;
    uint8_t *d = dst;
    for (int i = 0; i < rg->mem.nranges && left; i++) {
      uint64_t sz = rg->mem.ranges[i].size;
      if (o < base + sz) {
        uint64_t take = base + sz - o < left ? base + sz - o : left;
        uint64_t pa = rg->mem.ranges[i].paddr + (o - base);
        if (pass == 0 && (pa > win || take > win - pa)) { *outside = pa; return -1; }
        if (pass == 1) nv_rd_block(&ex->g->dev.vram, pa, d, (size_t)take);
        d += take; o += take; left -= take;
      }
      base += sz;
    }
  }
  return 0;
}

void exi_postmortem_desc(tinynv_exec_t *ex, uint64_t head_off) {
  if (ex->g->gsp.fault_have) tinynv_va_ledger_describe(ex->g->gsp.fault_va);
  tinynv_exec_region_t *rg = &ex->region[AR_DESC];
  if (!ex->arena_vram || !rg->shadow || !rg->mem.ranges) return;
  const char *e = getenv("TINYNV_POSTMORTEM_KB");
  uint64_t cap = (uint64_t)(e && *e ? atoi(e) : 1024) << 10;
  // the window starts at the head of the oldest unfinished compute batch: that chain is what the engine was running
  uint64_t lo = head_off & ~3ull;
  if (lo >= rg->size) lo = 0;
  if (cap > rg->size - lo) cap = rg->size - lo;
  if (!cap) return;
  uint8_t *vr = malloc((size_t)cap);
  if (!vr) return;
  double t0 = exi_now();
  uint64_t outside = 0;
  int unreadable = rd_desc_region(ex, rg, lo, vr, cap, &outside) != 0;
  double dt = exi_now() - t0;
  if (unreadable) {
    fprintf(stderr, "tinynv: POST-MORTEM: the descriptor region at physical %#llx lies outside the processor's %llu MB window "
            "onto video memory, so it cannot be read back from here and the shadow is scanned instead (what the driver "
            "built and sent, not what the engine read)\n", (unsigned long long)outside,
            (unsigned long long)(ex->g->dev.vram.size >> 20));
    memcpy(vr, rg->shadow + lo, (size_t)cap);
  }
  // A card that has stopped answering reads back all ones; comparing that to the shadow says nothing, so say so and scan
  // the shadow instead (delta delivery or not, it is what the driver built and sent)
  int vram_dead = !unreadable && ((const uint32_t *)vr)[0] == 0xffffffffu && ((const uint32_t *)vr)[cap / 8] == 0xffffffffu &&
                  ((const uint32_t *)vr)[cap / 4 - 1] == 0xffffffffu;
  if (vram_dead) {
    fprintf(stderr, "tinynv: POST-MORTEM: the read-back from video memory returned all ones (the card is not answering), "
            "so the shadow is scanned instead\n");
    memcpy(vr, rg->shadow + lo, (size_t)cap);
  }
  const uint32_t *V = (const uint32_t *)vr, *S = (const uint32_t *)(rg->shadow + lo);
  const uint32_t *L = rg->last_delivered ? (const uint32_t *)(rg->last_delivered + lo) : NULL;
  uint64_t dlo = rg->dirty_lo, dhi = rg->dirty_hi;
  unsigned n_vs = 0, n_vl = 0, n_sl = 0, shown = 0;
  fprintf(stderr, "tinynv: POST-MORTEM: descriptor region %#llx..%#llx (from the head of the oldest unfinished compute "
          "batch) read back from video memory in %.2f s (span being built, %#llx..%#llx, skipped)\n",
          (unsigned long long)lo, (unsigned long long)(lo + cap), dt, (unsigned long long)dlo, (unsigned long long)dhi);
  for (uint64_t i = 0; i < cap / 4; i++) {
    uint64_t off = lo + i * 4;
    if (off >= dlo && off < dhi) continue;
    int vs = V[i] != S[i], vl = L && V[i] != L[i], sl = L && S[i] != L[i];
    n_vs += vs; n_vl += vl; n_sl += sl;
    if ((vs || vl) && shown < 12) {
      fprintf(stderr, "tinynv:   +%#08llx  vram %#010x  shadow %#010x  last_delivered %#010x\n",
              (unsigned long long)off, V[i], S[i], L ? L[i] : 0u);
      shown++;
    }
  }
  fprintf(stderr, "tinynv:   dwords differing: vram!=shadow %u, vram!=last_delivered %u, shadow!=last_delivered %u\n",
          n_vs, n_vl, n_sl);
  if (ex->g->gsp.fault_have) {
    uint64_t fva = ex->g->gsp.fault_va;
    unsigned hits = 0;
    // any 8-byte value that could be a pointer to the faulting page or near it, with the offset of the launch it came from
    for (uint64_t off = 0; off + 8 <= cap && hits < 24; off += 4) {
      uint64_t v;
      memcpy(&v, vr + off, 8);
      if (v >= 0x1000000000ull && v + 0x200000 >= fva && v <= fva + 0x200000) {
        fprintf(stderr, "tinynv:   descriptor +%#llx (%+lld from the chain head) holds %#llx, %+lld bytes from the faulting address %#llx\n",
                (unsigned long long)(lo + off), (long long)(lo + off) - (long long)head_off, (unsigned long long)v,
                (long long)(v - fva), (unsigned long long)fva);
        // which kernel's launch carried it: the program address sits in the same descriptor, so look for a value that
        // lands in a kernel image the ledger knows
        char tg[56];
        for (uint64_t o2 = off > 1024 ? off - 1024 : 0; o2 + 8 <= cap && o2 < off + 1024; o2 += 4) {
          uint64_t w;
          memcpy(&w, vr + o2, 8);
          if (w >= 0x1000000000ull && tinynv_va_ledger_tag(w, tg, sizeof(tg)) && !strncmp(tg, "image ", 6)) {
            fprintf(stderr, "tinynv:     nearby descriptor value %#llx is inside %s (%+lld bytes away)\n",
                    (unsigned long long)w, tg, (long long)o2 - (long long)off);
            break;
          }
        }
        hits++;
      }
    }
    if (!hits) fprintf(stderr, "tinynv:   no 8-byte value in %llu KB of descriptors from the chain head is within 2 MB of the faulting address %#llx\n",
                       (unsigned long long)(cap >> 10), (unsigned long long)fva);
  }
  static const char *pn[] = {"none", "delta", "delta-skip", "inline", "copy"};
  uint64_t tot = ex->frec_n;
  fprintf(stderr, "tinynv: last descriptor flushes, newest first (path, span, launches, patches, upto, lap, flags: 1=delta fell back, 2=after a standstill):\n");
  for (unsigned k = 0; k < 16 && k < tot && k < 64; k++) {
    unsigned ix = (unsigned)((tot - 1 - k) % 64);
    fprintf(stderr, "tinynv:   #%llu %-10s %#llx..%#llx  n=%u patches=%u upto=%llu lap=%llu flags=%u\n",
            (unsigned long long)ex->frec[ix].seq, pn[ex->frec[ix].path < 5 ? ex->frec[ix].path : 0],
            (unsigned long long)ex->frec[ix].lo, (unsigned long long)ex->frec[ix].hi, ex->frec[ix].n, ex->frec[ix].ns,
            (unsigned long long)ex->frec[ix].upto, (unsigned long long)ex->frec[ix].wraps, ex->frec[ix].flags);
  }
  free(vr);
}

// Whether a small host-to-device copy rides in the pushbuffer instead of going to the copy engine.
//
// Session A timed the host side of a decode's token boundary call by call: seven copies - 20480, 4, 16, 8, 8, 512 and
// 4 bytes - cost ~370 us together, about 50 us each including the two synchronisations each one carries. That is 2.3%
// of a dense token and 4.8% of a mixture's, spent moving 21 KB, and six of the seven are under 512 bytes.
//
// ON by default since 2026-09-15, after it measured clean twice and +3% on both models - the largest validated win
// since copy-engine descriptor delivery. TINYNV_INLINE_UPLOAD=0 turns it off.
//
// It shipped off for a day because it changes the DATA path rather than an instrument: a write that did not land
// would have kernels reading stale memory, which op-verify and a byte-identical text catch - but "would catch" is a
// reason to measure behind a knob, not a reason to ship without one. Measured: op-verify 450/450 at three chain
// depths with 2,538 copies riding per run, text byte-identical, 27B 62.49 -> 64.49 twice and MoE 127.4 -> 131.4.
//
// The win is not the routing, which changed nothing on its own. It is that the upload stopped taking a batch: the
// bytes are held and emitted into the next compute batch, so six submits a token became zero. Session A established
// that the cost was getting a batch onto the ring rather than waiting for it, by removing the wait and seeing nothing
// move.
int tinynv_exec_inline_upload_mode(const char *e) { return !e || !*e || *e != '0'; }

// How many small uploads the driver will hold before one has to be pushed out. 16 is what a single-slot decode needs -
// seven a token with room to spare - and it is almost certainly too small for eight slots, where a step issues about
// seven per slot. TINYNV_INLINE_PEND=<n> sweeps it up to the fixed ceiling, so the default comes off a measured curve
// rather than out of the arithmetic, which is the same arithmetic that would have had me sizing a list against a
// number that turned out to be the wrong field.
unsigned tinynv_exec_pend_entries(const char *e) {
  if (!e || !*e) return 16;
  int n = atoi(e);
  if (n < 1) n = 1;
  if (n > TINYNV_INLINE_PEND_CAP_N) n = TINYNV_INLINE_PEND_CAP_N;
  return (unsigned)n;
}

// TINYNV_DELTA_DELIVERY's two tunables. Both are first estimates from arithmetic rather than swept defaults, which is
// why they are knobs: the sweep costs a card run each, not a rebuild.
//
// The gap: how many bytes of unchanged content two differing runs in one launch may straddle and still go out as one
// patch. A second tinynv_cmd_inline_upload call costs 8 header dwords (TINYNV_INLINE_DWORDS), so carrying up to 8
// dwords - 32 bytes - of unchanged data is never dearer than splitting around them, and at exactly 32 the merge wins
// the tie (one LAUNCH_DMA fewer for the engine). Rounded down to a dword multiple, since runs are dwords. 0 is a real
// value - only contiguous dwords merge - and not "unset"; a negative number is nonsense and reads as 0.
uint32_t tinynv_exec_delta_gap(const char *e) {
  if (!e || !*e) return 32;
  long n = atol(e);
  if (n < 0) n = 0;
  if (n > 65536) n = 65536;
  return (uint32_t)n & ~3u;
}

// The aggregate: a flush's patches' pushbuffer footprint, headers included, past which the flush takes the full
// delivery instead. KB on the command line because that is the unit it will be swept in; bytes here. 0 is not a
// budget anyone means (it would refuse every flush that had anything to say), so it and anything unreadable are the
// default. Capped at 256 KB: the command-buffer region is 512 KB (CMD_REGION_BYTES), one batch has to fit in it
// whole, and the same batch may carry up to 64 KB of held TINYNV_INLINE_UPLOAD bytes beside these.
uint32_t tinynv_exec_delta_aggregate(const char *e) {
  if (!e || !*e) return 128u * 1024u;
  long kb = atol(e);
  if (kb <= 0) return 128u * 1024u;
  if (kb > 256) kb = 256;
  return (uint32_t)kb * 1024u;
}

// How many launches the first chain after a standstill carries, so its descriptors fit in a pushbuffer and the batch
// that restarts the engine needs no copy engine. 0 means the mode is off and every chain is full depth.
//
// Off by default. It is the fix the whole token-boundary investigation arrives at, and it is also the least directly
// evidenced: the isolating experiment was confounded (writing a full chain's descriptors across the link costs about
// as much as the switch it removes, so the two arms differ by more than the copy engine), and this is the test that
// separates them rather than a conclusion drawn from one.
unsigned tinynv_exec_short_chain(const char *e) {
  if (!e || !*e) return 0;
  int n = atoi(e);
  if (n < 0) n = 0;
  if (n > TINYNV_EXEC_CHAIN_MAX) n = TINYNV_EXEC_CHAIN_MAX;
  return (unsigned)n;
}

// TINYNV_KERNEL_PROFILE: off unless asked. A run that stamps every descriptor is measuring, and the report at teardown
// says what it saw; nothing else about the run should find itself in that state by accident.
int tinynv_exec_kernel_profile(const char *e) { return e && *e && *e != '0'; }

// TINYNV_KEEPALIVE: off unless asked, until it has been measured on both decodes and soaked; TINYNV_KEEPALIVE_US is the
// spin's ceiling (the watchdog), 2,000 us unless asked, never under 50 or over 20,000.
// TINYNV_RING_ASYNC: off until measured on both decodes and soaked.
int tinynv_exec_ring_async(const char *e) { return e && *e && *e != '0'; }
// ON by default since 2026-09-19: a device-to-device copy on the copy queue makes batch_begin hand the launch chain
// over first, and a Mamba-hybrid token is 81 such copies among 611 launches - so its chain averaged 8 launches and it
// paid ~74 seams worth 3.7 ms of a 10 ms token. Served by the lent copy kernel the copy joins the chain instead.
// Measured interleaved: Nemotron Nano 9B 111.3/109.7 -> 143.5/144.0 tg128 (+30%, and past its native 140.6) with
// prefill 6,422 -> 7,159; the MoE and the dense 27B unchanged, which is the shape a targeted fix should have. Gated:
// op-verify 450/450 at three depths, both greedy texts and all three images byte-identical, a five-minute MTP soak
// clean. TINYNV_DTOD_VIA_COMPUTE=0 puts these copies back on the copy engine.
int tinynv_exec_dtod_via_compute(const char *e) { return !e || !*e || *e != '0'; }

// TINYNV_GRAPH_RESIDENT: off until measured on both decodes and soaked.
int tinynv_exec_graph_resident(const char *e) { return e && *e && *e != '0'; }
int tinynv_exec_keepalive(const char *e) { return e && *e && *e != '0'; }
unsigned tinynv_exec_keepalive_us(const char *e) {
  if (!e || !*e) return 2000;
  long n = atol(e);
  if (n < 50) return 2000;
  if (n > 20000) n = 20000;
  return (unsigned)n;
}

unsigned tinynv_exec_keepalive_min_kb(const char *e) {
  if (!e || !*e) return 64;
  long n = atol(e);
  if (n < 0) return 64;
  if (n > 1048576) n = 1048576;
  return (unsigned)n;
}

int tinynv_exec_keepalive_arm(tinynv_exec_t *ex, uint64_t *flag_va) {
  if (!ex->ka_flag.size) return tinynv_fail("the keep-alive flag was never allocated (TINYNV_KEEPALIVE is off)");
  uint32_t zero = 0;
  nv_wr_block(&ex->ka_flag.dma.view, 0, &zero, sizeof(zero));
  ex->ka_pending = 1;
  ex->ka_launched++;
  ex->launches_since_ka = 0;
  *flag_va = ex->ka_flag.va;
  return 0;
}

void tinynv_exec_keepalive_release(tinynv_exec_t *ex, int by_wait) {
  if (!ex->ka_pending) return;
  uint32_t one = 1;
  nv_wr_block(&ex->ka_flag.dma.view, 0, &one, sizeof(one));
  ex->ka_pending = 0;
  if (by_wait) ex->ka_released_wait++; else ex->ka_released_chain++;
}
// TINYNV_KERNEL_PROFILE_SKIP: windows not counted at the start of a run. Four unless asked - the load, the prompt and
// the first tokens, none of which is the steady decode the mean is meant to describe.
int tinynv_exec_kernel_profile_skip(const char *e) {
  if (!e || !*e) return 4;
  long n = atol(e);
  return n < 0 ? 4 : n > 100000 ? 100000 : (int)n;
}

// The Itanium scheme as nvcc applies it to a kernel: _Z, either a nested name (N ... E) or one length-prefixed
// identifier, then I ... E template arguments, of which only literals are read - L<type><value>E, the type a builtin
// letter or a length-prefixed enum name, S_ / S<n>_ repeating an earlier one. Anything else stops the reading and
// leaves "...", which is honest about a function-pointer argument (k_bin_bcast<&op_add, ...>) rather than a guess at
// it. The parameter list after the arguments is dropped: it is the same for every instantiation.
const char *tinynv_kernel_short_name(const char *m, char *out, size_t cap) {
  size_t o = 0;
  if (!cap) return out;
#define PUT(c) do { if (o + 1 < cap) out[o++] = (c); } while (0)
#define PUTS(s, n) do { for (size_t i_ = 0; i_ < (n); i_++) PUT((s)[i_]); } while (0)
  if (!m || m[0] != '_' || m[1] != 'Z') { snprintf(out, cap, "%s", m ? m : "?"); return out; }
  const char *p = m + 2;
  int nested = *p == 'N';
  if (nested) p++;
  int parts = 0;
  while (*p >= '0' && *p <= '9') {
    char *end;
    size_t n = strtoul(p, &end, 10);
    p = end;
    if (strlen(p) < n) { PUTS("...", 3); goto done; }
    if (parts++) PUTS("::", 2);
    PUTS(p, n);
    p += n;
    if (!nested) break;
  }
  if (nested && *p == 'E') p++;
  if (*p == 'I') {
    p++;
    PUT('<');
    char last_enum[48] = "";
    int args = 0;
    while (*p && *p != 'E') {
      if (args++) PUTS(", ", 2);
      if (*p != 'L') { PUTS("...", 3); break; }
      p++;
      char en[48] = "";
      int is_bool = 0;
      if (*p >= '0' && *p <= '9') {
        char *end;
        size_t n = strtoul(p, &end, 10);
        p = end;
        if (strlen(p) < n || n >= sizeof(en)) { PUTS("...", 3); break; }
        memcpy(en, p, n);
        en[n] = 0;
        p += n;
        memcpy(last_enum, en, sizeof(en));
      } else if (*p == 'S') {
        while (*p && *p != '_') p++;
        if (*p == '_') p++;
        memcpy(en, last_enum, sizeof(en));
      } else if (*p == 'b') { is_bool = 1; p++; }
      else if (*p && strchr("ijlmxyst", *p)) p++;
      else { PUTS("...", 3); break; }
      const char *v = p;
      if (*p == 'n') p++;
      while (*p >= '0' && *p <= '9') p++;
      if (*p != 'E') { PUTS("...", 3); break; }
      if (en[0]) { PUT('('); PUTS(en, strlen(en)); PUT(')'); }
      if (is_bool) { const char *b = v[0] == '1' ? "true" : "false"; PUTS(b, strlen(b)); }
      else {
        if (*v == 'n') { PUT('-'); v++; }
        PUTS(v, (size_t)(p - v));
      }
      p++;   // the E that closes the literal
    }
    PUT('>');
  }
done:
  out[o < cap ? o : cap - 1] = 0;
  return out;
#undef PUT
#undef PUTS
}

// TINYNV_DELTA_DELIVERY and TINYNV_DELTA_REWIND, resolved where test_exec_mode can drive them. Both on by default
// since 2026-09-19: sub-launch runs alone lose 44% on the MoE (every flush ~90 KB of pushbuffer), runs with the
// token-aligned rewind are a dense win and an MoE loss, and runs + rewind + tail release are a win on both (dense
// 27B 67.8 -> 70.7 tg128, MoE 35B-A3B ~161 -> ~166), byte-identical output, server and image paths clean
// (docs/handoff-2026-09-19.md). The rewind is meaningless without delivery, so it follows delivery off.
// OFF BY DEFAULT since 2026-10-15 (B; TINYNV_DELTA_DELIVERY=1 opts back in). On the 5090 with the D2D-kernel path,
// Flash-Next split 27/21 (llama.cpp e36df60, decode_bench short 256 x3, one window, base arms first and last): delivery on
// 38.5 tok/s, off 51.0 (= the V1-line binary's 50.6), tokens EQUAL on short and edit; REWIND=0, TAIL_RELEASE=0,
// STAGE_SINGLE=1 and QMD_MEMBAR=sys each moved it by <= 1.3. The 09-19 win above was measured before the D2D kernel.
int tinynv_exec_delta_delivery(const char *e) { return e && *e && *e != '0'; }

// 32,764 by default since 2026-09-19 (Antonio: "no reason not to take free percentages"): the one per-token upload
// above the old 4,096 cap - 8,192 bytes - riding the pushbuffer measured +2.3% on the MoE decode and +1.6% on the
// dense, op-verify 450/450 and both greedy texts byte-identical. TINYNV_INLINE_MAX=4096 is the old behaviour.
uint32_t tinynv_exec_inline_max(const char *e) {
  if (!e || !*e) return TINYNV_INLINE_MAX;
  long n = atol(e);
  if (n < 4) return TINYNV_INLINE_MAX;
  if (n > TINYNV_INLINE_MAX) n = TINYNV_INLINE_MAX;
  return (uint32_t)n & ~3u;
}

// "none" by default since 2026-09-19: a non-releasing descriptor's end-of-grid barrier measured +3% on the dense
// decode and nothing on the MoE, with op-verify 450/450 at three depths, both greedy texts byte-identical and a
// five-minute llama-server + MTP soak clean (docs/handoff-2026-09-19.md, 12:45-13:03). Releasing descriptors keep
// the system-scope barrier regardless. TINYNV_QMD_MEMBAR=sys is the oracle's choice, "gpu" the scope that bought
// nothing. Unrecognised spellings are the default, and the mode test pins which one that is.
int tinynv_exec_qmd_membar(const char *e) {
  if (!e || !*e) return TINYNV_QMD_MEMBAR_NONE;
  if (!strcmp(e, "sys")) return TINYNV_QMD_MEMBAR_SYS;
  if (!strcmp(e, "gpu")) return TINYNV_QMD_MEMBAR_GPU;
  return TINYNV_QMD_MEMBAR_NONE;
}
int tinynv_exec_qmd_invalidate(const char *e) {
  if (!e || !*e) return TINYNV_QMD_INVALIDATE_ALL;
  if (!strcmp(e, "cb0")) return TINYNV_QMD_INVALIDATE_CB0;
  if (!strcmp(e, "none")) return TINYNV_QMD_INVALIDATE_NONE;
  return TINYNV_QMD_INVALIDATE_ALL;
}
int tinynv_exec_delta_rewind(int delivery, const char *e) { return delivery && (!e || !*e || *e != '0'); }

// Whether a download waits for the compute to finish on the HOST before issuing its copy, instead of issuing the copy
// straight away and letting it wait on the card.
//
// Session A's measurement is what this exists to test. In a decode the logits copy ends 520-880 us after the token's
// last kernel retires, while the same transfer issued cold costs <=245 us end to end. The copy is not slow, it starts
// late - and the spread is the tell. llama.cpp issues the copy while compute is still running, so it lands on the copy
// channel behind an acquire on the compute timeline; a channel whose acquire is unsatisfied is switched out and
// revisited on the runlist's timeslice, which is a delay of up to a timeslice rather than a constant. The compute
// batch's own acquire on the descriptor delivery never stalls - 37 us - because that copy has already finished by the
// time the batch reaches it, so it never switches out. Prefill agrees: there the copy is issued into a compute that
// ends sooner relative to it and the same interval is 48-280 us.
//
// Waiting on the host first costs a poll (7 us granularity) and a submit (~30 us) and buys not being switched out. It
// is a knob rather than a change because it could be worse if the mechanism is something else, and because the two
// arms want measuring in the same session rather than across two builds.
int tinynv_exec_download_sync_first(const char *e) { return e && *e && *e != '0'; }

int tinynv_exec_chain_depth(const char *e) {
  if (!e || !*e) return TINYNV_EXEC_CHAIN_DEFAULT;
  int n = atoi(e);
  if (n < 1) n = 1;
  if (n > TINYNV_EXEC_CHAIN_MAX) n = TINYNV_EXEC_CHAIN_MAX;
  return n;
}

// And the delivery path, resolved the same way. On unless TINYNV_ARENA_DMA starts with '0', and forced off with a
// reason when the arena is in host memory, where there is nothing to deliver across.
int tinynv_exec_arena_dma(const char *e, int arena_vram, const char **why) {
  int on = !(e && *e && *e == '0');
  if (!on) { if (why) *why = "TINYNV_ARENA_DMA=0 was asked for"; return 0; }
  if (!arena_vram) { if (why) *why = "the arena is in host memory, so there is nothing to deliver"; return 0; }
  if (why) *why = (e && *e) ? "TINYNV_ARENA_DMA was asked for" : "the default";
  return 1;
}

// Which submission path to take, and the words for why - the startup line has to name what decided it, and "the
// default" is a different report from "you asked for this", especially now that the default is the faster path.
//
// The two environment values are arguments rather than read here so that the whole table can be checked without a GPU
// and without touching the environment (test_exec_mode). Offline there is otherwise no way to see this decision at all:
// tinynv_exec_init is reached only after a card has booted, so before this test the shipping default could only be
// confirmed by running on hardware, which is the one thing a default flip should not require.
//
// A value is off when it starts with '0' and on when it is anything else non-empty, which is the convention the other
// knobs in this file already use. Empty or unset is not an answer either way.
//
// When the two contradict, the synchronous path wins and the line says so. That is deliberate: TINYNV_SYNC=1 is what
// someone adds to a command line that already carries TINYNV_ASYNC=1 - every script and note in this project still has
// it - and they are adding it because something is wrong and they want the proven path. Silently keeping async there
// would make a debugging step do nothing while appearing to work.
int tinynv_exec_sync_mode(const char *async, const char *sync, const char **why) {
  int on_async = async && *async, on_sync = sync && *sync;
  int ask_sync  = (on_sync && *sync != '0') || (on_async && *async == '0');
  int ask_async = (on_async && *async != '0') || (on_sync && *sync == '0');
  if (ask_sync && ask_async) {
    *why = "TINYNV_SYNC and TINYNV_ASYNC ask for opposite things; taking the synchronous path";
    return 1;
  }
  if (ask_sync)  { *why = on_sync ? "TINYNV_SYNC was asked for" : "TINYNV_ASYNC=0 was asked for"; return 1; }
  if (ask_async) { *why = on_async ? "TINYNV_ASYNC was asked for" : "TINYNV_SYNC=0 was asked for"; return 0; }
  *why = "the default";
  return 0;
}
