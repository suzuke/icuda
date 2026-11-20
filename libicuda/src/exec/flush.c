// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: the pending chain: chained descriptors, tinynv_exec_flush, delta delivery, the held inline uploads (inline_pend).
#include "exec_internal.h"


// Hold bytes for the next compute batch to carry. The caller has already checked they fit.
void exi_inline_pend_push(tinynv_exec_t *ex, uint64_t dst, const void *src, uint32_t len) {
  memcpy(ex->inline_pend_buf + ex->inline_pend_bytes, src, len);
  ex->inline_pend[ex->inline_pend_n].dst = dst;
  ex->inline_pend[ex->inline_pend_n].off = ex->inline_pend_bytes;
  ex->inline_pend[ex->inline_pend_n].len = len;
  ex->inline_pend_n++;
  ex->inline_pend_bytes += len;
}

// Room for one more held span of `len` bytes?
static int inline_pend_fits(const tinynv_exec_t *ex, uint32_t len) {
  return ex->inline_pend_n < ex->inline_pend_max && ex->inline_pend_bytes + len <= ex->inline_pend_bytes_max;
}

// Hand over the chain built so far: one launch method for the head, and the descriptors carry the rest. Each descriptor
// releases its own timeline value when its kernel finishes, so there is no release in the command stream and no
// wait-for-idle between kernels - which is the whole point, since that wait is what stopped one kernel overlapping the
// next. The last value in the chain is what the timeline reaches.
// What the chain has to be true of before it is handed over. This is not defensive tidiness: the way this goes wrong is
// a kernel running beside the one it depends on, which produces a wrong number rather than a fault, intermittently and
// only under load. A chain that does not link, or a timeline value released twice or never, is exactly that bug one
// step earlier, where it can still be turned into a refusal. Cheap - a few reads per flush, against a kernel launch.
static int chain_is_sound(tinynv_exec_t *ex, int n) {
  uint64_t base = ex->reserved - (uint64_t)n;   // the chain releases base+1 .. base+n, in order
  for (int i = 0; i < n; i++) {
    const char *why = NULL;
    // Tail-only: every link but the last must be silent, and the last carries the whole chain's value. Checking the
    // shape that was asked for rather than either shape is the point - a check that accepts both cannot tell a chain
    // built wrong from a chain built the other way.
    // Under TINYNV_KERNEL_PROFILE every stamped link releases too - its own value, into its own ring slot - and the
    // check is the same one: the value a link releases is the one it reserved, whichever address it goes to.
    int stamped = ex->kprof_on && ex->chain[i].kslot < TINYNV_KPROF_SLOTS;
    int releases = ex->no_chain_deps ? 0 : (!ex->tail_release || stamped || i == n - 1);
    uint64_t want = base + 1 + (uint64_t)i;   // the tail's is ex->reserved, which is base + n
    uint64_t next = ex->no_chain_deps ? 0 : (i + 1 < n ? ex->chain[i + 1].va : 0);
    if (tinynv_qmd_link_check(&ex->chain[i].qmd, releases, want, next, &why))
      return tinynv_fail("launch %d of %d in the chain is wrong: %s", i, n, why ? why : "unspecified");
  }
  return 0;
}

// TINYNV_DELTA_DELIVERY's per-flush budget. Once every launch's patches are known, their pushbuffer footprint - the
// data AND the eight header dwords each tinynv_cmd_inline_upload call costs (TINYNV_INLINE_DWORDS) - is capped as a
// whole flush against ex->delta_aggregate_max (TINYNV_DELTA_AGGREGATE_KB; tinynv_exec_delta_aggregate has the
// default). Deliberately not TINYNV_INLINE_MAX: that number prices ONE small copy against the copy engine moving it
// instead; the real alternative on a miss here is the FULL delivery of the whole flush's dirty span - ~192 KB through
// the mirror and the copy engine, and at a token boundary the channel switch that comes with it (libtinynv-design.md
// SS4f). Processor writes cost ~4.2us/KB (SS4d: 1.5 KB at a launch's descriptor is 6.3 us of ~7), so the budget is a
// ceiling and not a target: the point of sub-launch runs is that a flush's genuine change is a few tens of KB.
//
// Headers are counted since 2026-09-19 because with runs they are a real fraction: a flush of a thousand small patches
// carries 32 KB of headers alone, and a cap that priced only the data would let the batch outgrow what the check said
// it was. The 64 KB this replaces counted data only and was sized against the per-launch envelope, which overstated
// genuine change 7-10x; neither number has been swept on hardware, which is why it is a knob and not a constant.
//
// One patch's pushbuffer cost in dwords. A run longer than TINYNV_INLINE_MAX goes out as several calls (the emit loop
// in tinynv_exec_flush), so the headers are per piece. This is the one place that arithmetic lives: the reservation
// (want_dwords) and the emit loop are both exact in terms of it, and a batch sized by one and filled by the other is
// the shape of bug the command buffer refuses at the push ("holds %u dwords and the batch needs more") rather than
// at the card, which is where it belongs.
static uint32_t delta_span_dwords(uint32_t len) {
  uint32_t pieces = (len + TINYNV_INLINE_MAX - 1) / TINYNV_INLINE_MAX;
  return 8u * pieces + len / 4u;
}

int tinynv_delta_runs(const uint8_t *fresh, const uint8_t *last, uint32_t lo, uint32_t hi, uint32_t gap,
                      tinynv_delta_span_t *out, unsigned max, tinynv_delta_span_t *envelope) {
  // Dwords, not bytes, because that is what an inline upload carries (submit.c: a whole number of dwords at a 4-byte
  // aligned address). Diffing at the granularity the patch is made at leaves nothing to widen afterwards - the
  // widening that once crashed a run ("an inline upload is a whole number of dwords, not 1542 bytes", 2026-09-19)
  // has nothing left to do, and a run can never be a byte wider than the dwords that differ.
  unsigned n = 0;
  int over = 0;
  envelope->lo = hi;
  envelope->hi = lo;
  for (uint32_t j = lo; j < hi; j += 4) {
    if (!memcmp(fresh + j, last + j, 4)) continue;
    if (j < envelope->lo) envelope->lo = j;
    envelope->hi = j + 4;
    if (over) continue;   // past max: only the envelope is still being tracked, and the caller will use that
    // Close enough to the run before it that carrying the unchanged dwords between them costs less than a second
    // call's headers would, so it rides with that run. At the default gap the two costs are equal at the boundary
    // and the merge wins the tie: fewer calls is fewer LAUNCH_DMAs for the engine to process, which a dword count
    // does not price at all.
    if (n && j - out[n - 1].hi <= gap) { out[n - 1].hi = j + 4; continue; }
    if (n == max) { over = 1; continue; }
    out[n].lo = j;
    out[n].hi = j + 4;
    n++;
  }
  return over ? -1 : (int)n;
}

static int flush_chain(tinynv_exec_t *ex) {
  PROF_START(ex);
  int n = ex->nchain;
  ex->nchain = 0;   // before anything that could come back through batch_begin
  // The tail could not be known while the chain was growing, so its release is attached here, once it is. It carries
  // the last value the chain reserved, which is the only value anything waits for: every wait in this file is for what
  // submit_batch was told, and that is this number.
  // Under the profile the tail's release carries the gpu clock as well as the value: a four word report instead of
  // two, payload at +0 where the timeline has always been read and the clock at +8. Nothing else changes - same slot,
  // same address, same moment, eight more bytes into a 128 byte stride.
  // A descriptor that releases the timeline publishes its writes system-wide whatever TINYNV_QMD_MEMBAR asked of the
  // others: the release is what the host, the copy engine and the next chain's acquire trust, and a release carries no
  // barrier of its own (tinynv_qmd_release sets address, payload and size only).
  if (ex->tail_release && !ex->no_chain_deps && ex->qmd_membar != TINYNV_QMD_MEMBAR_SYS &&
      tinynv_qmd_membar(&ex->chain[n - 1].qmd, TINYNV_QMD_MEMBAR_SYS))
    return -1;
  // TINYNV_KERNEL_PROFILE: the tail was stamped by its descriptor like every other launch, until now. That slot has
  // to carry the timeline, so the stamp is taken off it and the tail is stamped by a command-stream release with
  // wait-for-idle into the same ring slot instead, appended below after the launch. Nothing depends on the second
  // release slot of a descriptor, whose behaviour nobody has established (the retraction further down).
  uint32_t ktail = ex->kprof_on ? ex->chain[n - 1].kslot : TINYNV_KPROF_SLOTS;
  // A chain that was built before a wait and is handed over after it runs after the idle the wait saw: its first
  // launch is the boundary, not the next one built. Normally nothing is pending across a wait and this is idle.
  if (ex->kprof_on && ex->kboundary_pending && ex->chain[0].kslot < TINYNV_KPROF_SLOTS) {
    ex->kslot[ex->chain[0].kslot].boundary = 1;
    ex->kboundary_pending = 0;
  }
  if (ktail < TINYNV_KPROF_SLOTS) {
    if (tinynv_qmd_release_clear(&ex->chain[n - 1].qmd)) return -1;
    ex->kslot[ktail].tail = 1;
  }
  if (ex->tail_release && !ex->no_chain_deps &&
      tinynv_qmd_release(&ex->chain[n - 1].qmd, ex->sem.va + SEM_SLOT(0), ex->reserved, ex->profile ? 1 : 0) < 0)
    return tinynv_fail("the last descriptor has no free release slot");
  // Why the clock rides on the timeline's own release rather than a second one of its own.
  //
  // RETRACTED, and the retraction matters more than the arrangement. This comment used to say "the second release slot
  // simply does not fire for us after the first descriptor, and I do not know why" - stated as an established property
  // of the hardware, on the evidence that changing the writer changed nothing in A's raw pairs. That evidence was
  // real and the conclusion was false. Neither writer was running: the flush-time release this stamped is behind
  // TINYNV_TAIL_RELEASE, which is OFF unless asked for, so both "fixes" edited code that a decode never executes. The
  // one value that appeared came from a setup batch on another path, which is why the stuck tail was always the FIRST
  // batch's end.
  //
  // I left that false mechanism in the code for an hour after correcting the behaviour, which is the worse half: a
  // wrong fix gets found, a wrong explanation sitting in a comment gets believed. There is no evidence either way
  // about whether a descriptor's second release slot works, and anyone who needs it should find out rather than read
  // it here.
  //
  // What is true is the arrangement below: the clock rides on the release that advances the timeline, which
  // demonstrably fires on every chain because the host is already waiting on it. Same slot, same moment, and it
  // cannot be stale relative to the value that satisfied the wait, because it IS that value's report.
  if (chain_is_sound(ex, n)) return -1;

  // The descriptors were edited in place while the chain grew - each one's pointer to the next is written when the next
  // arrives - so they are copied out only now that no more editing can happen.
  for (int i = 0; i < n; i++) memcpy(ex->chain[i].host, ex->chain[i].qmd.b, TINYNV_QMD_BYTES);

  // What this chain's own descriptors release, captured before anything else can take a number. The delivery below
  // submits a batch of its own, and a submitted batch takes the next timeline value - so after it, ex->reserved is the
  // COPY's value and no longer the chain's. Submitting the chain with that number is what stalled every delivered
  // chain on hardware: the compute slot was declared to reach a value its descriptors never release, so the first wait
  // on it sat out its whole timeout while the engine, correctly, had nothing left to do.
  const uint64_t chain_upto = ex->reserved;
  // From here until the chain is submitted, NOTHING may take a timeline value on the compute queue. The chain's
  // descriptors release base+1..chain_upto, and the chain batch is handed over LAST - so a compute batch submitted in
  // this window releases a HIGHER value first and the timeline goes backwards by the length of the chain.
  //
  // That is the bug that made inline uploads corrupt the dense 27B: held bytes were pushed out here, inside the
  // delivery copy's batch_begin, as a compute batch of their own. A's logs name it exactly - "12952 after 13070" is a
  // drop of 118, which is a chain - and it was deterministic per build because the arena and the load sequence are.
  ex->in_chain_flush = 1;

  // Hand the descriptors over by copy engine, before the batch that will read them is begun - so that batch_begin
  // below sees the copy as the last queue used and emits the acquire that orders the two. The copy in turn acquires on
  // the previous compute chain, which is what stops it overwriting descriptors a running chain is still reading.
  // A SMALL descriptor span rides in the compute batch itself, so there is no copy-engine batch and therefore no
  // cross-queue acquire and no channel switch at all.
  //
  // This is the thing the whole boundary investigation arrives at. The copy engine delivering descriptors is the last
  // copy-engine work at a token boundary, and the switch between the two channels costs ~700 us on about half the
  // tokens. Writing a full chain's ~192 KB across the link instead is ~800 us, worse; inlining a full chain does not
  // fit in a pushbuffer. What fits is a SHORT first chain - and the gap-depth curve prices one at ~22 us of chain
  // overhead (gap(d) = 1.0 + 22/d across five depths), so two launches cost the token ~20 us to take the handoff off
  // its critical path.
  //
  // Correctness is the same argument as any other held span: emitted after the acquire that orders the batch, before
  // the launch method that reads them, flushed by the same FLUSH_ONLY the caller's tensors get.
  //
  // TINYNV_DELTA_DELIVERY: the span about to be delivered, captured before any branch below clears it, so
  // last_delivered can be brought up to date at the end regardless of which path actually did the delivering.
  uint64_t delta_lo = ex->region[AR_DESC].dirty_lo, delta_hi = ex->region[AR_DESC].dirty_hi;
  int delta_handled = 0;
  int fpath = 0;           // how this flush's descriptors were delivered, for the post-mortem ring: 1 delta, 2 delta-skip, 3 inline, 4 copy
  unsigned fflags = 0;
  // This flush's patches and their footprint, hoisted out of the block below because the actual write happens after
  // batch_begin() further down - see the comment there for why it moved. The spans themselves live in ex->delta_span.
  unsigned delta_pend_n = 0;
  uint32_t delta_pend_dwords = 0;
  if (ex->delta_delivery && ex->region[AR_DESC].last_delivered && ex->arena_dma &&
      ex->wraps[AR_DESC] && delta_hi > delta_lo) {
    // Trusted only past the region's first lap (wraps[AR_DESC] set): before that, last_delivered has never been
    // compared against a real prior delivery at this address, so there is nothing yet to diff against honestly.
    //
    // Per launch, and within a launch per run. A flush holds up to chain_max launches before delivering (n here), and
    // one min-max diff over that much content reads as "almost 100% different" the instant even one byte differs
    // near each end - measured on hardware 2026-09-18 (TINYNV_DELTA_VERBOSE), which is why the single-envelope
    // version of this that shipped in a4f9010 was a correctness-safe no-op in practice. One envelope per launch
    // (c728085) then found the same shape one level down: every launch's ~1.5 KB span carries some genuine change
    // each token, but only 40-240 bytes of it - 3-15% of the envelope, measured 2026-09-19 - so the envelope
    // overstated a flush's change 7-10x, and raising the budget only moved where it missed. tinynv_delta_runs finds
    // the runs of dwords that actually differ, which is the granularity the change occurs at: a KV-cache offset here,
    // a pair of address dwords there, each advancing by a fixed stride a token (libtinynv-design.md SS4h).
    //
    // All-or-nothing per flush, checked before anything is pushed: either every launch's own patches fit inline, or
    // none of them are pushed here and the flush falls through to the existing full-span paths below untouched.
    // Committing some launches' patches here and then letting a fallback path resend the same bytes as part of a
    // wider copy would deliver a byte twice under two different values of "what's there now" - a correctness bug,
    // not a slower correct answer - which is why the check pass below commits nothing until it has looked at
    // every launch in the chain.
    uint8_t *sh = ex->region[AR_DESC].shadow, *ld = ex->region[AR_DESC].last_delivered;
    // DIAGNOSTIC ONLY, TINYNV_DELTA_VERBOSE: the first three flushes through here in full, then only the misses.
    // Each pass through this block ends in exactly one of delta_n, delta_skip_n and delta_full_n, so their sum is
    // how many came before this one.
    int verbose = getenv("TINYNV_DELTA_VERBOSE") != NULL;
    // Full-depth flushes only: the first flushes after a rewind are one-launch chains from the prompt phase, and
    // diagnosing those (as this did until 2026-09-19 12:2x) says nothing about the decode chains the delta path lives
    // on. Three of at least 64 launches, then only the misses.
    // ...and not the first ones of those either: the first decode token's chains are diffed against the PROMPT's
    // prefill chains at the same addresses (different kernels, different shapes), the one token the rewind cannot
    // help - 44-65 KB of genuine change a flush, measured 2026-09-19 - where the steady state is ~2 KB. Flushes 31-33
    // are three tokens into the decode.
    static int seen;
    if (verbose && n >= 64) seen++;
    int diag = verbose && n >= 64 && seen > 30 && seen <= 33;
    unsigned ns = 0, changed = 0;   // patches recorded so far across every launch checked, and launches that had any
    uint32_t need_dwords = 0, need_bytes = 0, env_bytes = 0;
    int all_fit = 1;
    for (int i = 0; i < n; i++) {
      uint32_t lo = (uint32_t)(ex->chain[i].va - ex->region[AR_DESC].mem.va), hi = lo + ex->chain[i].len;
      // Room in the flat list for this launch's runs: its own per-launch cap, and never so much that a launch still
      // to come in this chain is left without the one slot its envelope needs. Holding one slot back per remaining
      // launch means every launch always has room for at least its envelope, so a full list can only ever cost a
      // launch its runs, never the flush its fast path (TINYNV_DELTA_SPANS_MAX >= TINYNV_EXEC_CHAIN_MAX makes the
      // reservation possible from the first launch on; asserted beside the define).
      unsigned room = TINYNV_DELTA_SPANS_MAX - ns - (unsigned)(n - 1 - i);
      if (room > TINYNV_DELTA_LAUNCH_RUNS_MAX) room = TINYNV_DELTA_LAUNCH_RUNS_MAX;
      tinynv_delta_span_t env;
      int k = tinynv_delta_runs(sh, ld, lo, hi, ex->delta_gap, ex->delta_span + ns, room, &env);
      if (env.hi <= env.lo) continue;   // this launch is byte-identical to its last delivery - nothing to send for it
      uint32_t run_dwords = 0, run_bytes = 0;
      for (int r = 0; r < k; r++) {
        run_bytes += ex->delta_span[ns + r].hi - ex->delta_span[ns + r].lo;
        run_dwords += delta_span_dwords(ex->delta_span[ns + r].hi - ex->delta_span[ns + r].lo);
      }
      uint32_t env_dwords = delta_span_dwords(env.hi - env.lo);
      // The cheaper of the two shapes, priced in pushbuffer dwords. At the default gap the runs can never cost more
      // than the envelope - every gap kept is longer than the headers it saves - so this only decides anything when
      // the gap is swept below that or the runs overflowed their room. It is the decision either way, so it is made
      // here rather than assumed.
      if (k < 0 || env_dwords <= run_dwords) {
        ex->delta_span[ns] = env;
        k = 1;
        run_dwords = env_dwords;
        run_bytes = env.hi - env.lo;
        ex->delta_collapse_n++;
      }
      if (diag) {
        fprintf(stderr, "libtinynv: delta runs: launch %d envelope %u B (%u dw) -> %d run%s %u B (%u dw)\n", i,
                env.hi - env.lo, env_dwords, k, k == 1 ? "" : "s", run_bytes, run_dwords);
        // And WHERE, for the first eight launches of the flush: which dwords of the descriptor slot or which bytes of
        // the constant buffer changed since the previous token. This is the ground truth a chain-replay field
        // classifier would be built from (docs/driver/chain-replay-plan.md SS2, "one thing the logs cannot tell me"):
        // a release payload sits in the QMD, a per-token parameter in cbuf0 past the driver's own 0x380 bytes.
        if (i < 8)
          for (int r = 0; r < k; r++) {
            uint32_t off = ex->delta_span[ns + r].lo - lo, len = ex->delta_span[ns + r].hi - ex->delta_span[ns + r].lo;
            if (off < TINYNV_QMD_SLOT_BYTES)
              fprintf(stderr, "libtinynv:   launch %d run %d: QMD dwords %u..%u\n", i, r, off / 4, (off + len) / 4 - 1);
            else
              fprintf(stderr, "libtinynv:   launch %d run %d: cbuf0 +%u..+%u (%s)\n", i, r, off - TINYNV_QMD_SLOT_BYTES,
                      off - TINYNV_QMD_SLOT_BYTES + len - 1,
                      off - TINYNV_QMD_SLOT_BYTES < 0x380 ? "driver parameters" : "kernel parameters");
          }
      }
      // Capped as a whole flush by pushbuffer footprint, headers included - see delta_span_dwords and the comment
      // above tinynv_exec_flush for why that and not TINYNV_INLINE_MAX. This is the only way the pass falls back now:
      // a run longer than one call carries is split at emit time, and the list always has room for an envelope.
      if (need_dwords + run_dwords > ex->delta_aggregate_max / 4u) {
        all_fit = 0;
        if (verbose && ex->delta_full_n <= 20)
          fprintf(stderr, "libtinynv: delta miss #%llu: launch %d of %d takes the flush's patches to %u dwords "
                          "(%u patches, %u B genuine before it), past TINYNV_DELTA_AGGREGATE_KB\n",
                  (unsigned long long)ex->delta_full_n + 1, i, n, need_dwords + run_dwords, ns + (unsigned)k,
                  need_bytes);
        break;
      }
      ns += (unsigned)k;
      need_dwords += run_dwords;
      need_bytes += run_bytes;
      env_bytes += env.hi - env.lo;
      changed++;
    }
    if (diag)
      fprintf(stderr, "libtinynv: delta flush: %d launches, %u changed, envelope %u B, genuine %u B in %u patches, "
                      "pushbuffer %u B with headers%s\n", n, changed, env_bytes, need_bytes, ns, need_dwords * 4u,
              all_fit ? "" : " - DID NOT FIT");
    // One line per full-depth flush for the whole run, so alignment can be read as a trace rather than sampled: a
    // token whose launch sequence differs from the previous token's (a kernel variant or split count chosen from the
    // KV length, one launch more or fewer) shifts every later launch and reads as tens of KB; an aligned one as ~2.
    else if (verbose && n >= 64)
      fprintf(stderr, "libtinynv: delta flush #%d: %d launches, %u changed, genuine %u B, %u patches\n", seen, n, changed,
              need_bytes, ns);
    if (all_fit) {
      // Nothing above touched arena state - safe to commit now that every launch has been checked. The actual
      // tinynv_cmd_inline_upload calls happen after batch_begin() below, once the chain's own command buffer
      // exists to write them into; ex->delta_span[0..delta_pend_n) and delta_pend_dwords (set here) are what that
      // later code reads.
      delta_pend_n = ns;
      delta_pend_dwords = need_dwords;
      // Ownership moves over the whole originally-dirty span regardless of how many launches actually had bytes to
      // send, same as the full-span paths below: every launch in the chain read consistently as of this delivery,
      // not just the ones that changed.
      tinynv_arena_mark(&ex->region[AR_DESC], delta_lo, delta_hi, chain_upto);
      ex->region[AR_DESC].dirty_lo = ex->region[AR_DESC].dirty_hi = 0;
      if (ns) {
        ex->hybrid_n++;
        ex->delta_n++;
        ex->delta_bytes += need_bytes;
        ex->delta_span_n += ns;
        ex->delta_pb_bytes += need_dwords * 4u;
      } else {
        // Every launch in the chain matched its last delivery - a decode step can repeat a cache-hit prefix
        // exactly. Ownership still has to move; no bytes need to.
        ex->delta_skip_n++;
      }
      delta_handled = 1;
      fpath = ns ? 1 : 2;
    } else {
      // The flush's genuine change is bigger than the budget (a chain shape that does not match what was here last
      // lap, or a real bulk change) - fall through to the existing full-span paths below, unchanged. Conservative on
      // purpose: this is never worse than today's behaviour, only sometimes not as good as it could be.
      ex->delta_full_n++;
      fflags |= 1;
    }
  }
  if (!delta_handled && ex->hybrid_delivery && ex->arena_dma &&
      ex->region[AR_DESC].dirty_hi > ex->region[AR_DESC].dirty_lo &&
      ex->region[AR_DESC].dirty_hi - ex->region[AR_DESC].dirty_lo <= TINYNV_INLINE_MAX &&
      inline_pend_fits(ex, (uint32_t)(ex->region[AR_DESC].dirty_hi - ex->region[AR_DESC].dirty_lo))) {
    uint64_t lo = ex->region[AR_DESC].dirty_lo, len = ex->region[AR_DESC].dirty_hi - lo;
    exi_inline_pend_push(ex, ex->region[AR_DESC].mem.va + lo, ex->region[AR_DESC].shadow + lo, (uint32_t)len);
    tinynv_arena_mark(&ex->region[AR_DESC], lo, lo + len, chain_upto);
    ex->region[AR_DESC].dirty_lo = ex->region[AR_DESC].dirty_hi = 0;
    ex->hybrid_n++;
    fpath = 3;
  }
  if (!delta_handled && ex->arena_dma && ex->region[AR_DESC].dirty_hi > ex->region[AR_DESC].dirty_lo) {
    uint64_t lo = ex->region[AR_DESC].dirty_lo, len = ex->region[AR_DESC].dirty_hi - lo;
    // One sequential write into memory the engine can read, in place of the same bytes going out as scattered
    // four-byte register writes. Same volume, and this way the processor writes it once, in order.
    memcpy((uint8_t *)ex->mirror.dma.va + lo, ex->region[AR_DESC].shadow + lo, (size_t)len);
    // Against the chain that reads these descriptors rather than the copy that delivers them: the chain finishing
    // implies the copy did, since it acquires on it, and the bytes are in use until the chain is done with them.
    tinynv_arena_mark(&ex->region[AR_DESC], lo, lo + len, chain_upto);
    ex->region[AR_DESC].dirty_lo = ex->region[AR_DESC].dirty_hi = 0;
    // Written but not announced. The compute batch built just below is the next thing out, and its submit announces
    // both - one read before two doorbells instead of one read each. That read is a message to another process here, so
    // it costs a full round trip and drains whatever writes are queued ahead of it, which is why halving the count is
    // worth more than the microseconds suggest. Every flush in delivery mode was paying for two.
    ex->defer_ring = 1;
    fpath = 4;
    int rc = tinynv_exec_copy(ex, ex->region[AR_DESC].mem.va + lo, ex->mirror.va + lo, len);
    ex->defer_ring = 0;
    if (rc) return -1;
  }
  // Whichever path just ran (delta patch, full inline, full copy, or none because there was nothing dirty) has
  // now made video memory match shadow across the whole originally-dirty span: the delta path patched only what
  // differed because the rest was already correct there, and the two full-span paths always send the whole span.
  // Bringing last_delivered up to date here, once, regardless of which branch fired, is what makes the NEXT lap's
  // diff honest - a bug in this line, and only this line, would be the one way this feature could ever go from
  // "sometimes not as good as it could be" to "wrong": if the recorded mirror ever drifts from the bytes actually
  // resident, a future skip could omit an update that had to reach video memory.
  if (ex->region[AR_DESC].last_delivered && delta_hi > delta_lo)
    memcpy(ex->region[AR_DESC].last_delivered + delta_lo, ex->region[AR_DESC].shadow + delta_lo, delta_hi - delta_lo);
  {
    unsigned fk = (unsigned)(ex->frec_n % 64);
    ex->frec_n++;
    ex->frec[fk].seq = ex->frec_n; ex->frec[fk].lo = delta_lo; ex->frec[fk].hi = delta_hi; ex->frec[fk].upto = chain_upto;
    ex->frec[fk].wraps = ex->wraps[AR_DESC]; ex->frec[fk].n = (uint32_t)n; ex->frec[fk].ns = delta_pend_n;
    ex->frec[fk].path = (uint32_t)fpath; ex->frec[fk].flags = fflags | (ex->after_stall ? 2u : 0u);
  }

  uint64_t va;
  tinynv_cmdbuf_t c;
  // Four dwords per launch method, and in the unlinked mode every descriptor needs its own rather than the head
  // alone carrying the rest.
  // Eight more under the profile for the tail stamp appended below.
  // Room for this flush's own delta patches, on top of batch_begin()'s own reservation for whatever TINYNV_INLINE_UPLOAD
  // has pending: delta_span_dwords per patch, summed in the check pass above - exact because every run is a dword
  // multiple by construction (tinynv_delta_runs diffs dwords) and the emit loop below splits a long run into pieces
  // exactly as delta_span_dwords priced them.
  uint32_t want_dwords = (ex->no_chain_deps ? 48 + 4 * (uint32_t)n : 48) + (ex->profile ? 8u : 0u) +
                         (ktail < TINYNV_KPROF_SLOTS ? 8u : 0u) + delta_pend_dwords;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, want_dwords, &c, &va)) return -1;
  // Written here, not queued through inline_pend: batch_begin() has already reserved the room want_dwords asked
  // for and drained whatever TINYNV_INLINE_UPLOAD had pending into this same c, in that order, ahead of this -
  // same "after the acquire, before anything the caller appends" placement inline_pend's own drain relies on
  // (see batch_begin), just written directly since these were never held anywhere else to begin with.
  if (delta_pend_n) {
    const uint8_t *sh = ex->region[AR_DESC].shadow;
    for (unsigned s = 0; s < delta_pend_n; s++)
      // A run longer than one call carries (TINYNV_INLINE_MAX) goes out as consecutive pieces; each is a whole
      // number of dwords at a dword-aligned address because the run is and TINYNV_INLINE_MAX is.
      for (uint32_t off = ex->delta_span[s].lo; off < ex->delta_span[s].hi; off += TINYNV_INLINE_MAX) {
        uint32_t len = ex->delta_span[s].hi - off;
        if (len > TINYNV_INLINE_MAX) len = TINYNV_INLINE_MAX;
        if (tinynv_cmd_inline_upload(&c, ex->region[AR_DESC].mem.va + off, sh + off, len)) return -1;
      }
  }

  // Wait for the chain before this one. A chain orders the kernels inside it - each descriptor schedules the next - but
  // nothing ordered one chain against the next, because the thing that used to do that was the wait-for-idle release
  // this whole change removed. So two chains ran at once: their descriptors wrote the same slot, a later chain's tail
  // landed before an earlier chain's, and the timeline went 2041 then 1885. That is not a reporting artefact, it is
  // dependent kernels from different chains running side by side, which is the bug the chaining was meant to avoid,
  // one level up from where I fixed it.
  //
  // One acquire per chain, not per launch: thirty-two kernels still pipeline inside it, and only the seam between
  // chains is serialised. That is the cost of correctness here and it is a thirty-second of what the old release cost.
  // (That acquire is emitted by batch_begin now, at the head of the batch and before any held bytes it carries - see
  // there. Emitting it here, after them, is what let held uploads land underneath the previous chain.)
  // the caches have to forget what the last kernel left in them, or this one reads its predecessor's constants
  if (tinynv_cmd_memory_barrier(&c)) return -1;
  if (ex->no_chain_deps) {
    // Every descriptor launched from the command stream, nothing scheduling anything, and the batch ending in a
    // host-method release that waits for the engine to go idle - which is what makes the wait afterwards mean
    // "all of them finished" when no descriptor can be trusted to be last.
    for (int i = 0; i < n; i++) if (tinynv_cmd_launch(&c, ex->chain[i].va)) return -1;
    if (tinynv_cmd_release(&c, ex->sem.va + SEM_SLOT(0), chain_upto)) return -1;
  } else if (tinynv_cmd_launch(&c, ex->chain[0].va)) return -1;
  // When this batch's work actually ends, and it has to be a host release that waits for idle rather than the
  // timeline's own report.
  //
  // The report was wrong and the way it was wrong is the lesson. Every descriptor releases its value to one address
  // and each overwrites the last, so the report should hold the final descriptor's payload and clock. A saw
  // "payload N-2" on every refill and I dismissed the two-release lag as microseconds against a 1.8 ms gap. That
  // assumed descriptors are interchangeable. They are not: the LAST descriptor of a decode token is the lm_head -
  // 248,320 rows of Q4_K against the hidden state, ~700 MB of weights, ~400 us - which is the biggest kernel in the
  // token. Stamping two releases early put the lm_head's whole duration inside every "dry engine" figure of the day,
  // and it fits both models: the mixture's lm_head is ~170 us and its number is ~150-200 us lower.
  //
  // So the tail comes from a release that cannot be ambiguous about which work it followed. WFI, its own address,
  // nothing else writing there. The ordering it imposes already exists - every chain opens with an acquire on the
  // previous chain's timeline value - and it is profile-only regardless.
  // Not on the driver's own work. A download served by a caller's kernel is still a launch, and it would otherwise
  // stamp "the token's last kernel finished" partway through the boundary it is part of.
  if (ex->profile && !ex->internal_work && tinynv_cmd_release_clocked(&c, ex->sem.va + SEM_TS_TAIL, chain_upto))
    return -1;
  // The tail's stamp (TINYNV_KERNEL_PROFILE): the clock when the engine went idle after this chain, into the tail's
  // own ring slot, with the tail's own value as the payload the harvest checks. The chain after this one is ordered
  // behind it on the channel, so by the time a later timeline value is seen this has been written.
  if (ktail < TINYNV_KPROF_SLOTS && tinynv_cmd_release_clocked(&c, ex->kring.va + 16ull * ktail, chain_upto))
    return -1;
  ex->flush_lo = chain_upto - (uint64_t)n + 1;
  ex->flush_n = n;
  ex->pending_head_va = ex->chain[0].va;
  ex->pending_head_sum = exi_qmd_sum(ex->chain[0].host);
  ex->in_chain_flush = 0;
  // The keep-alive, if one is spinning, is let go just before the caller's chain is handed over: the chain acquires on
  // the keep-alive's own timeline value, which it releases the moment it sees the flag. The driver's own work (the
  // keep-alive launch itself, a download by kernel) does not release it.
  if (!ex->internal_work) tinynv_exec_keepalive_release(ex, 0);
  ex->chain_submit = 1;   // TINYNV_CE_ROUTE: its launches were attributed to their streams as they joined
  int chain_rc = exi_submit_batch(ex, &ex->g->gsp.compute_q, &c, va, chain_upto, n);
  ex->chain_submit = 0;
  if (chain_rc) return -1;
  // Once per chain rather than once per launch: see tinynv_exec_run. This reports on work already handed over, which
  // is what it reported on before too - a launch that has not been submitted cannot have faulted.
  { PROF_START(ex); int bad = tinynv_gsp_poll(ex->g); PROF_END(ex, PROF_POLL);
    if (bad) return tinynv_fail("gsp-rm reported a fault, logged above"); }
  PROF_END(ex, PROF_FLUSH);
  return 0;
}

// The chain, and then any uploads still held for a batch to carry (nothing was pending to carry them): a compute batch of
// their own. After this nothing the caller asked for is still only in host memory. D-H8: a drain that left held bytes
// behind returned with an upload into memory its caller was about to unmap still to be sent.
int exi_flush_held(tinynv_exec_t *ex) {
  if (tinynv_exec_flush(ex)) return -1;
  if (!ex->inline_pend_n) return 0;
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va)) return -1;
  ex->submitting_inline = 1;
  int rc = exi_run(ex, &ex->g->gsp.compute_q, &c, va);
  ex->submitting_inline = 0;
  return rc ? -1 : 0;
}

// D-H5: the chain is taken off the pending list before anything that can fail, so a flush that fails has lost the
// caller's launches; and in_chain_flush, set part-way through, is cleared here on every exit rather than at one line
// nine failure returns away from where it was set. A failed flush poisons the exec with its cause.
int tinynv_exec_flush(tinynv_exec_t *ex) {
  if (exi_refuse(ex)) return -1;
  if (!ex->nchain) return 0;
  int n = ex->nchain;
  int rc = flush_chain(ex);
  ex->in_chain_flush = 0;
  if (rc) {
    char why[200];
    snprintf(why, sizeof why, "%s", tinynv_last_error());
    return exi_poison(ex, "a flush failed after taking its %d launches (%s)", n, why);
  }
  return 0;
}
