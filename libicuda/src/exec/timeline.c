// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: the timeline: semaphores, q_last/reserved/timeline, the waits (tinynv_exec_wait, ce_wait), idle, and the exec's
// lifetime (init, fini). Everything else asks this file "has value V passed".
#include "exec_internal.h"
#include <sched.h>
#include <stdarg.h>

int exi_poison(tinynv_exec_t *ex, const char *fmt, ...) {
  if (!ex->poisoned) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ex->poison_why, sizeof ex->poison_why, fmt, ap);
    va_end(ap);
    ex->poisoned = 1;
    fprintf(stderr, "libtinynv: the exec is poisoned: %s. Every later launch, copy and wait is refused\n", ex->poison_why);
  }
  return tinynv_fail("the exec is poisoned (%s): nothing more is built, submitted or waited for", ex->poison_why);
}

// The ring, announced (or an asynchronous announcement completed) from inside the exec. A ring that fails leaves
// staged work unannounced, whose values may then never be released (D-H3): every such failure poisons, with its
// cause. The only ring calls in the exec are these two and the submit path's own (batch.c), which poisons too; the
// copy channel's whole submissions go through exi_submit. Behind all of them submit.c latches the path broken itself
// (g->submit_broken), which exi_refuse turns into a poison for any caller that did not.
int exi_submit(tinynv_exec_t *ex, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {
  if (!tinynv_submit(ex->g, q, cmdbuf_va, dwords)) return 0;
  char why[200];
  snprintf(why, sizeof why, "%s", tinynv_last_error());
  return exi_poison(ex, "a batch could not be submitted (%s)", why);
}
int exi_ring(tinynv_exec_t *ex) {
  if (!tinynv_submit_ring(ex->g)) return 0;
  char why[200];
  snprintf(why, sizeof why, "%s", tinynv_last_error());
  return exi_poison(ex, "staged work could not be announced (%s)", why);
}
int exi_ring_complete(tinynv_exec_t *ex) {
  if (!tinynv_submit_ring_complete(ex->g)) return 0;
  char why[200];
  snprintf(why, sizeof why, "%s", tinynv_last_error());
  return exi_poison(ex, "an asynchronous announcement did not complete (%s)", why);
}

int exi_refuse(tinynv_exec_t *ex) {
  // the submit path latched itself broken (submit.c): whoever called it, the exec cannot hand anything over again
  if (ex->g && ex->g->submit_broken && !ex->poisoned) exi_poison(ex, "the submit path failed (%s)", ex->g->submit_why);
  if (ex->batch_open && !ex->poisoned) {
    // This backstop knows the batch was abandoned, but not which prior error caused it.
    exi_poison(ex, "a batch was begun and never handed over");
  }
  return ex->poisoned ? exi_poison(ex, "%s", ex->poison_why) : 0;
}


double exi_now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// The timeline semaphore, read back through the same view the recorder sees, so this path is replayable like the rest.
uint64_t exi_sem_read_slot(tinynv_exec_t *ex, int q) {
  uint64_t v = 0;
  nv_rd_block(&ex->sem.dma.view, SEM_SLOT(q), &v, sizeof(v));
  // A slot is written by one channel, which retires in order, so it must never go backwards. If it does, the whole
  // scheme this file rests on is void - an acquire can be parked on a value that has already been and gone - and that
  // is worth saying loudly rather than discovering again three probes later.
  if (v > ex->sem_high[q]) ex->sem_high[q] = v;
  else if (v < ex->sem_high[q]) {
    // Rate limited, and it has to be: a wait spins on this, so one report per read turned a stalled run into a 4.4 GB
    // log. The first few say what is happening and the count at the stall says how much of it there was; nothing after
    // that is information.
    if (ex->nbackwards++ < 8)
      fprintf(stderr, "tinynv: the %s timeline went backwards, %llu after %llu - a slot is being written by more than "
              "one thing\n", q ? "copy" : "compute", (unsigned long long)v, (unsigned long long)ex->sem_high[q]);
    else if (ex->nbackwards == 8)
      fprintf(stderr, "tinynv: (further backwards reads counted, not printed)\n");
  }
  return v;
}

// What both queues have finished, which is the smaller promise: a caller waiting for "everything" waits for each queue
// to have reached what it was last asked for, and those are different numbers on the same counter.
int exi_sem_reached(tinynv_exec_t *ex, uint64_t value) {
  for (int q = 0; q < 2; q++) {
    uint64_t want = ex->q_last[q];
    // A pending keep-alive is the driver's work, not the caller's: while it is the last thing on the compute queue, a
    // wait is satisfied by everything before it, and the spin goes on until the next chain is handed over.
    if (q == 0 && ex->ka_pending && want == ex->ka_value && want) want--;
    if (want > value) want = value;          // only as far as the caller asked
    if (want && exi_sem_read_slot(ex, q) < want) return 0;
  }
  return 1;
}

// TINYNV_CE_ROUTE: the CE channel's slot, read the same way. One channel writes it, in order, so it never goes back.
static uint64_t ce_read(tinynv_exec_t *ex) {
  uint64_t v = 0;
  nv_rd_block(&ex->sem.dma.view, SEM_CE, &v, sizeof(v));
  if (v > ex->ce_high) ex->ce_high = v;
  else if (v < ex->ce_high && ex->nbackwards++ < 8)
    fprintf(stderr, "tinynv: the dedicated copy channel's timeline went backwards, %llu after %llu\n", (unsigned long long)v,
            (unsigned long long)ex->ce_high);
  return v;
}

// Wait for the CE channel to reach `value`. Clamped to what has been submitted: a value past that has no batch that
// will ever release it, and waiting for it is a hang rather than a wait.
int exi_ce_wait(tinynv_exec_t *ex, uint64_t value, double seconds) {
  if (value > ex->ce_reserved) value = ex->ce_reserved;
  if (!value || ce_read(ex) >= value) return 0;
  if (exi_ring(ex)) return -1;
  double t0 = exi_now(), deadline = t0 + seconds, next_probe = t0 + PROBE_AFTER_S;
  while (ce_read(ex) < value) {
    double t = exi_now();
    if (t >= next_probe) {   // past 250 ms only: a wait that ends sooner issues nothing extra (lost.c)
      next_probe = t + PROBE_EVERY_S;
      if (tinynv_gpu_probe(ex->g, "a copy-channel wait's health check")) return -1;
    }
    if (t > deadline) {
      int bad = tinynv_gsp_poll(ex->g);
      uint32_t get = 0, put = 0;
      uint64_t pub = 0;
      tinynv_queue_state(ex->g, &ex->g->gsp.ce_copy_q, &get, &put, &pub);
      return tinynv_fail("the dedicated copy channel (engine %#x) did not reach %llu in %.0f s: its slot holds %llu, its "
                         "ring get %u put %u with %llu published; %s", ex->g->gsp.ce_engine, (unsigned long long)value,
                         seconds, (unsigned long long)ce_read(ex), get, put, (unsigned long long)pub,
                         bad ? "gsp-rm reported an error, printed above" : "gsp-rm reports nothing wrong");
    }
  }
  return 0;
}

int tinynv_exec_wait_ce(tinynv_exec_t *ex, uint64_t value, double seconds) {
  return ex->ce_route && value ? exi_ce_wait(ex, value, seconds) : 0;
}

// Stage B. The order record of whoever is calling: its stream's, or the legacy one. A record from before a timeline
// rebase has its graphics values forgotten - the rebase idled everything, so they are all done.
tinynv_exec_order_t *exi_dep(tinynv_exec_t *ex, tinynv_exec_order_t *o) {
  if (o->epoch != ex->ce_epoch) { o->q[0] = o->q[1] = 0; o->epoch = ex->ce_epoch; }
  return o;
}
tinynv_exec_order_t *exi_caller(tinynv_exec_t *ex) { return exi_dep(ex, ex->ord ? ex->ord : &ex->leg); }
// The CE value a graphics batch built for the caller must acquire: its stream's own routed copies and the legacy
// stream's (blocking-stream rule); everything, for the legacy stream itself, or in stage A.
uint64_t exi_caller_need_ce(tinynv_exec_t *ex) {
  if (ex->ce_conservative || !ex->ord) return ex->ce_reserved;
  uint64_t a = exi_dep(ex, ex->ord)->ce, b = ex->leg.ce;
  return a > b ? a : b;
}
// The graphics values a routed copy for the caller must acquire, by the same rule.
void exi_caller_want_q(tinynv_exec_t *ex, uint64_t want[2]) {
  for (int q = 0; q < 2; q++) {
    if (ex->ce_conservative || !ex->ord) { want[q] = ex->q_last[q]; continue; }
    uint64_t a = exi_dep(ex, ex->ord)->q[q], b = exi_dep(ex, &ex->leg)->q[q];
    want[q] = a > b ? a : b;
  }
}
void exi_note_q(tinynv_exec_order_t *o, int q, uint64_t v) { if (v > o->q[q]) o->q[q] = v; }

void tinynv_exec_order_record(tinynv_exec_t *ex, uint64_t q[2], uint64_t *ce, uint32_t *epoch) {
  exi_caller_want_q(ex, q);
  *ce = ex->ce_route ? exi_caller_need_ce(ex) : 0;
  *epoch = ex->ce_epoch;
}

// TINYNV_CE_ROUTE stage B: the launch is its stream's work from here (a routed copy after it on the stream waits for
// compute >= at), and the chain's batch must acquire what this stream is ordered after on the CE channel.
void tinynv_exec_order_launch(tinynv_exec_t *ex, uint64_t at) {
  if (!ex->ce_route) return;
  exi_note_q(exi_caller(ex), 0, at);
  uint64_t need = exi_caller_need_ce(ex);
  if (need > ex->chain_need_ce) ex->chain_need_ce = need;
}

void tinynv_exec_order_wait(tinynv_exec_t *ex, const uint64_t q[2], uint64_t ce, uint32_t epoch) {
  if (!ex->ord) return;   // the legacy stream is ordered after everything already
  tinynv_exec_order_t *o = exi_dep(ex, ex->ord);
  if (epoch == ex->ce_epoch) { exi_note_q(o, 0, q[0]); exi_note_q(o, 1, q[1]); }
  if (ce > o->ce) o->ce = ce;
}

int tinynv_exec_reached_ce(tinynv_exec_t *ex, uint64_t value) {
  if (!ex->ce_route || !value) return 1;
  if (value > ex->ce_reserved) value = ex->ce_reserved;
  if (exi_ring(ex)) return -1;
  return ce_read(ex) >= value;
}

int tinynv_exec_reached(tinynv_exec_t *ex, uint64_t value) {
  // Staged and not announced is work the engine has not been told about: announce it first, exactly as the wait does,
  // or a query of an event recorded behind it would read "not yet" forever.
  if (exi_ring(ex)) return -1;
  return exi_sem_reached(ex, value);
}

int tinynv_exec_wait(tinynv_exec_t *ex, uint64_t value, double seconds) {
  if (exi_refuse(ex)) return -1;   // D-H5: a poisoned exec's values may never be released; say so instead of waiting
  // A pending keep-alive is let go before a wait that needs the compute queue past it (the driver's own later work,
  // which never happens on a decode); a wait that needs no more than what came before it leaves the spin alone.
  if (ex->ka_pending && ex->q_last[0] != ex->ka_value) tinynv_exec_keepalive_release(ex, 1);
  // Anything staged and not announced is work the engine has not been told about, so waiting for it would sit out the
  // whole timeout. This is normally empty; it is not when a flush failed between staging the delivery and submitting
  // the chain that would have announced it, and that is exactly the path where a hang would be hardest to read.
  // A ring that fails leaves staged work unannounced (D-H3): poisoned.
  // D-M6: taken once, here, so a wait nested below a yielding one (none today) could never give the lock up too
  int may_yield = ex->yield_next && ex->unlock && ex->relock;
  ex->yield_next = 0;
  if (exi_ring(ex)) return -1;
  PROF_START(ex);
  uint64_t was = ex->prof_ns[PROF_WAIT];
  int spun = 0;
  double t0 = exi_now(), deadline = t0 + seconds, next_probe = t0 + PROBE_AFTER_S;
  for (;;) {
    // `done` decides; `v` is only for saying where things stand, and with a slot per queue there is no single number
    // for that any more. The compute slot is the one worth naming, because that is where the launches report.
    int done = exi_sem_reached(ex, value);
    uint64_t v = exi_sem_read_slot(ex, 0), vcopy = exi_sem_read_slot(ex, 1);
    if (done) {
      // Everything the engine has passed is no longer interesting, and dropping it here is what keeps room for the
      // oldest thing that is still outstanding - which is the one a stall needs to show.
      uint64_t reached = v < vcopy ? vcopy : v;
      // The engine is idle at this instant if nothing submitted on the compute queue is still outstanding, and then
      // whatever is launched next ends an interval that holds idle time and the host's turnaround rather than a
      // kernel. Not `spun`: a wait that found the work already done leaves the engine exactly as idle, and the
      // first run of this instrument put several whole-token intervals on rope_multi and k_bin_bcast that way.
      // The resident token's chain stamps, read once its last chain's value has been reached.
      if (ex->profile && ex->graph_last_n && v >= ex->graph_last_at0 + (uint64_t)ex->graph_last_n - 1) {
        uint64_t prev = 0;
        for (int k = 0; k < ex->graph_last_n; k++) {
          uint64_t pay = 0, clk = 0;
          nv_rd_block(&ex->sem.dma.view, SEM_TS_CHAIN(k), &pay, sizeof(pay));
          nv_rd_block(&ex->sem.dma.view, SEM_TS_CHAIN(k) + 8, &clk, sizeof(clk));
          if (pay == ex->graph_last_at0 + (uint64_t)k && k && clk > prev && clk - prev < 100000000ull) { ex->graph_chain_ns[k] += clk - prev; ex->graph_chain_n[k]++; }
          prev = clk;
        }
        ex->graph_last_n = 0;
      }
      if (ex->kprof_on) {
        exi_kprof_harvest(ex, v, 1);
        if (v >= ex->q_last[0]) ex->kboundary_pending = 1;
      }
      int keep = 0;
      for (int i = 0; i < ex->ntrail; i++)
        if (ex->trail[i].upto > reached) ex->trail[keep++] = ex->trail[i];
      ex->ntrail = keep;
      // Counted on the way out rather than at the top, because whether this call stood still is only known here.
      PROF_END(ex, PROF_WAIT);
      // Harvest first, arm second, and the order is the whole of it: the slot the "from" lives in is overwritten by
      // every batch, so a pair has to be closed before the next one is opened.
      if (ex->profile && ex->refill_armed) {
        uint64_t started = 0, reached = 0;
        nv_rd_block(&ex->sem.dma.view, SEM_TS_START + 8, &started, sizeof(started));
        // When the engine REACHED this batch, as against when it was allowed to proceed. The difference is the
        // acquire - on the launch path, waiting for the copy engine to deliver this batch's descriptors.
        nv_rd_block(&ex->sem.dma.view, SEM_TS_PRE + 8, &reached, sizeof(reached));
        ex->refill_reach_raw = reached;
        // A refill can only be forward in time. Anything else means the pair did not belong together - the head
        // timestamp had not landed when this was read - and a negative interval is worth discarding loudly rather than
        // folding into an average that then looks plausible.
        // Bounded, and the bound is the point. A refill gap is microseconds; a decode token is milliseconds. Anything
        // near a second is not a gap, it is two numbers that do not belong to the same clock - which is precisely what
        // this instrument reported for a day, at 3.35 SECONDS, while looking like an answer. The two halves come from
        // different mechanisms now (a host semaphore method for the head, a descriptor's second release slot for the
        // tail) and both write the gpu's clock at +8 of a 16-byte report - which test_headers holds against NVIDIA's
        // own NvGpuSemaphore, so it is a checked fact rather than the belief it was for an hour. The bound stays
        // anyway: the offset was only ever one of the ways two timestamps can fail to be on the same clock.
        // The raw pair, for the first few. Three wrong answers have come out of this instrument today and each time I
        // reasoned from the derived number to a cause and was wrong. The two inputs say immediately which kind of
        // wrong it is: a zero tail means the descriptor never wrote, a small integer means we are reading the payload
        // instead of the clock, and two plausible clocks far apart mean they are not the same clock.
        // Two windows, because the first eight refills are all prefill - A spotted that the printed pairs were ~2 ms
        // apart at the start of a run, which is pp256, so they said nothing about a decode. The second window opens
        // partway in, where a batch is a token.
        //
        // And the report's PAYLOAD beside its timestamp, which is the decisive one. Each descriptor releases its own
        // value to this address and the host waits for the last. If the payload read back is the LAST descriptor's
        // value while the timestamp beside it is the FIRST descriptor's clock, then the two halves of one 16 byte
        // report came from different releases - which means the later releases wrote two words where they were told
        // four, and per-descriptor timestamps are not a mechanism we can use. If both halves agree, they are not.
        unsigned w = ex->refill_raw_n < TINYNV_REFILL_RAW / 2                              ? ex->refill_raw_n
                   : (ex->refill_n + ex->refill_bad >= ex->refill_raw_from) ? ex->refill_raw_n : TINYNV_REFILL_RAW;
        if (w < TINYNV_REFILL_RAW) {
          uint64_t payload = 0;
          nv_rd_block(&ex->sem.dma.view, SEM_SLOT(0), &payload, sizeof(payload));
          ex->refill_raw[w][0] = ex->refill_from;
          ex->refill_raw[w][1] = started;
          ex->refill_raw[w][2] = payload;
          // q_last[0], not ex->timeline. ex->timeline is the highest value handed to EITHER queue, and the descriptor
          // delivery copy takes numbers after the chain's, so comparing against it reported "payload is NOT the last
          // value" on every healthy refill. The label was wrong, not the data, and it is why the two-release lag read
          // as a defect in the report rather than as the tail being stamped before the lm_head.
          ex->refill_raw[w][3] = ex->q_last[0];
          // The copy engine's clock as captured at the stall, so the 833 us it reports can be read against the tail
          // rather than inferred from a mean. A's sweeps say the logits transfer costs <=245 us end to end after any
          // idle this decode produces, so either this interval contains something other than the transfer or the
          // capture is not where I think it is - and a mean cannot tell those apart.
          ex->refill_raw[w][4] = ex->refill_copy_from;
          // `reached` and the copy's start, raw. A's column: the bimodal ~490/~1,150 interval lies after the tiny
          // copies (the host times those and they are steady at ~370 us on 23 of 24 tokens), so it is between the
          // refill batch's doorbell and its first method executing. reached splits that in two - if reached moves with
          // the population it is the compute engine's pickup after the doorbell; if reached is steady and head-reached
          // moves, it is the acquire on the descriptor delivery, whose 37 us MEAN would be hiding a bimodal 37/740.
          ex->refill_raw[w][5] = ex->refill_reach_raw;
          ex->refill_raw[w][6] = ex->refill_cstart;
          ex->refill_raw_n = w + 1;
        }
        // A tail that has not moved since the last refill is a specific failure with a specific cause - the report
        // being read is not the one the completed work wrote - and it is worth naming rather than counting as "not
        // physical". It cost three card runs to find by hand, twice because I had stamped a release that the running
        // configuration does not execute, and the symptom was always this: one value, stuck, while the head advanced.
        if (ex->refill_from && ex->refill_from == ex->refill_last_tail) ex->refill_stuck++;
        ex->refill_last_tail = ex->refill_from;
        // HEAD TO HEAD, which is the token period as the card sees it and cannot be fooled by where the tail sits.
        //
        // A found the sixth instrument of mine today measuring an interval that was not the one its label named: with
        // the download and the tiny uploads both served on the compute queue, the last thing to stamp a tail before a
        // refill is one of THOSE batches, a few hundred microseconds into what used to be the boundary. tail->head
        // duly collapsed to ~200 us and the bimodality "vanished" - while the token period barely moved, because the
        // interval had shrunk around the thing it was measuring rather than the thing getting cheaper.
        //
        // The head stamp is emitted only on a refill batch, so the gap between consecutive heads IS one token. It does
        // not care which batches stamp tails, how many queues are involved, or what the driver reroutes next.
        if (ex->refill_prev_head && started > ex->refill_prev_head) {
          uint64_t period = started - ex->refill_prev_head;
          if (period < 100000000ull) {
            ex->refill_period_ns += period;
            ex->refill_period_n++;
            // And again over the decode window alone. A caught the mean reading 18.3 ms on a run whose tokens are
            // 15.7 ms: the heads include prefill and warm-up batches, whose spacing is not a token, and they drag it
            // up by ~2.5 ms. That is a mean over a mixed population - the same shape that hid the answer twice today
            // - and the fix is to say which population, not to pick a cleverer average.
            if (ex->refill_n + ex->refill_bad >= ex->refill_raw_from) {
              ex->refill_period_dec_ns += period;
              ex->refill_period_dec_n++;
            }
          }
        }
        ex->refill_prev_head = started;
        uint64_t gap = started > ex->refill_from ? started - ex->refill_from : 0;
        if (gap && gap < 100000000ull) {           // 100 ms
          ex->refill_ns += gap;
          ex->refill_n++;
          if (gap > ex->refill_max_ns) ex->refill_max_ns = gap;
          // Inside the accepted branch, and that is the fix rather than a tidy-up. These had a bound of their own -
          // none - while the gap had one, so refill 0's four second load gap went into this mean and nowhere else. It
          // came out as "12,071 us before the engine reached the batch" inside a 1,775 us gap: one sample in 411
          // carrying 4.2 seconds. A saw the number was not physical; the cause was not the one either of us proposed,
          // and it was visible in the arithmetic without another card run - 12,071 x 411 is 4.96 s, which is refill 0
          // plus 410 ordinary gaps.
          //
          // The rule this should have followed from the start: a derived number must be accepted or rejected by the
          // SAME test as the number it decomposes, or the two disagree and the disagreement looks like physics.
          // How much of the gap the copy engine was still working through after the last kernel retired.
          if (ex->refill_copy_from > ex->refill_from && started >= ex->refill_copy_from) {
            ex->refill_copy_ns += ex->refill_copy_from - ex->refill_from;
            ex->refill_copy_n++;
            // And the split: how long the copy engine took to BEGIN, against how long the transfer then ran.
            if (ex->refill_cstart >= ex->refill_from && ex->refill_copy_from >= ex->refill_cstart) {
              ex->refill_cwait_ns += ex->refill_cstart - ex->refill_from;
              ex->refill_crun_ns += ex->refill_copy_from - ex->refill_cstart;
              ex->refill_cstart_n++;
            }
          }
          if (reached > ex->refill_from && started >= reached) {
            ex->refill_reach_ns += reached - ex->refill_from;
            ex->refill_acq_ns += started - reached;
            ex->refill_reach_n++;
          }
        } else {
          ex->refill_bad++;
        }
        ex->refill_armed = 0;
      }
      // Not profile-gated, unlike refill_pending beside it: the short first chain is a MODE, and a mode that only
      // works while you are measuring is not a mode. That mistake cost three card runs this morning in the other
      // direction - instrumenting a branch the running configuration never takes.
      if (spun) ex->after_stall = 1;
      if (spun && ex->profile) {
        ex->prof_ns[PROF_BLOCKED] += ex->prof_ns[PROF_WAIT] - was;
        ex->prof_n[PROF_BLOCKED]++;
        // The finish time of the batch that just satisfied this wait, taken now because the refill will overwrite it.
        // +8 of the compute timeline's own report: the clock at the moment the value the host just waited for was
        // released. See tinynv_exec_flush for why this is not a slot of its own.
        nv_rd_block(&ex->sem.dma.view, SEM_TS_TAIL + 8, &ex->refill_from, sizeof(ex->refill_from));
        // And what the copy engine had last finished at this same instant. A's point, and it is a real hole in every
        // bracket so far: the tail above is a COMPUTE clock - the token's last kernel - but between that kernel and
        // the next batch the copy engine reads the logits back to the host, ~600 KB to 1 MB over thunderbolt. That
        // work is real, necessary, and invisible to anything stamped on the compute queue, so it has been sitting
        // inside "the engine takes 1.7 ms to reach a batch already on its ring" as though it were latency.
        //
        // Read HERE rather than at the harvest, and that is the whole trick: by harvest time the refill batch's own
        // descriptor delivery has overwritten this slot. At this instant the last copy to have finished is the one
        // the host was waiting for.
        nv_rd_block(&ex->sem.dma.view, SEM_TS_COPY + 8, &ex->refill_copy_from, sizeof(ex->refill_copy_from));
        nv_rd_block(&ex->sem.dma.view, SEM_TS_CSTART + 8, &ex->refill_cstart, sizeof(ex->refill_cstart));
        // The engine has just gone idle and the host is about to start building again. Whatever goes out next is the
        // refill, and it is the only batch whose start time is worth knowing.
        ex->refill_pending = 1;
        ex->refill_asked++;
        // The host's own clock at the moment the engine went idle, and how much launch-building this driver had done
        // by then. Paired at the arm below, these say whether the gap the gpu reports is the host taking that long to
        // come back - and if it is, how much of it was spent inside libtinynv rather than above it.
        //
        // This is the question that decides who fixes it. The gpu says the engine is dry for ~1.8 ms a token. If the
        // host turnaround over the same interval is ~1.8 ms, the engine is dry because nobody gave it work; if it is
        // much less, the work was submitted and the engine took its time starting. Those have nothing in common.
        ex->refill_host_t0 = ex->refill_submit_from = exi_now();
        ex->refill_build_t0 = ex->prof_ns[PROF_LAUNCH];
      }
      return 0;
    }
    spun = 1;

    // The health check (lost.c). The semaphore is host memory, so this spin touches nothing else: without it a server
    // that has gone, or a card whose windows were cleared, is found only by the timeout - 30 s later, on 2026-11-18.
    double t = exi_now();
    // D-M6: past the first 50 us (the decode-sized waits that end sooner keep the lock, and their latency), every turn
    // of the poll gives the caller's lock up for one scheduler yield. Nothing of the exec is read while it is given up;
    // on taking it back, a teardown or a poisoning that happened meanwhile ends the wait.
    if (may_yield && t - t0 > 50e-6) {
      ex->waiters++;
      ex->unlock(ex->lock_arg);
      sched_yield();
      ex->relock(ex->lock_arg);
      ex->waiters--;
      if (ex->closing) return tinynv_fail("the gpu was put down while this wait was in progress");
      if (ex->poisoned) return exi_refuse(ex);
      t = exi_now();
    }
    if (t >= next_probe) {
      next_probe = t + PROBE_EVERY_S;
      if (tinynv_gpu_probe(ex->g, "a wait's health check")) return -1;
    }
    if (t > deadline) {
      // Before giving up, ask the firmware. An engine that faults says so on the status queue, and the message names
      // what it faulted on; without this the driver reports "it did not finish" and knows nothing else.
      int bad = tinynv_gsp_poll(ex->g);
      char what[160];
      // An address beats a pointer to the scrollback. The report above carries the kind and the access as well, but the
      // one number that decides where to look next belongs in the sentence that says the work did not finish.
      if (bad && ex->g->gsp.fault_have)
        snprintf(what, sizeof(what), "an engine faulted on address %#llx - the kind and the access are printed above",
                 (unsigned long long)ex->g->gsp.fault_va);
      else if (bad && ex->g->gsp.fault_sm_have)
        snprintf(what, sizeof(what), "no mmu fault, but an SM reports error %#x, so a kernel did something illegal "
                 "rather than touched something unmapped", ex->g->gsp.fault_sm_esr);
      else if (bad && ex->g->gsp.err_fn)
        snprintf(what, sizeof(what), "gsp-rm reported event %u (%s), payload %u bytes, printed above",
                 ex->g->gsp.err_fn,
                 ex->g->gsp.err_fn == TINYNV_MSG_EVENT_MMU_FAULT_QUEUED ? "mmu fault" : "error log",
                 ex->g->gsp.err_len);
      else if (bad)
        snprintf(what, sizeof(what), "gsp-rm refused something, which is recorded above but is not a fault report");
      else
        snprintf(what, sizeof(what), "gsp-rm reports nothing wrong, so the work was never picked up rather than "
                                     "attempted - look at what was submitted, not at what ran");
      // Where the engine stopped relative to the last chain. This is the difference between "a chain was never
      // dispatched" and "a chain was dispatched and stopped partway", which are different bugs with different fixes,
      // and no amount of staring at the two bare numbers separates them.
      char where[240] = "";
      if (ex->flush_n && ex->tail_release) {
        // Say it plainly rather than reporting a position derived from values that are no longer published. A chain
        // that releases only at its tail cannot be located from the timeline: the number either reached the end or it
        // did not, and everything in between is invisible by construction.
        snprintf(where, sizeof(where), " [only the last launch of each chain reports (the default; TINYNV_TAIL_RELEASE=0 "
                 "releases per launch): the chain covering %llu..%llu %s, and WHERE inside it the engine stopped "
                 "cannot be known - re-run with TINYNV_TAIL_RELEASE=0 to find out]", (unsigned long long)ex->flush_lo,
                 (unsigned long long)(ex->flush_lo + (uint64_t)ex->flush_n - 1),
                 v >= ex->flush_lo + (uint64_t)ex->flush_n - 1 ? "completed" : "did not complete");
      } else if (ex->flush_n) {
        uint64_t hi = ex->flush_lo + (uint64_t)ex->flush_n - 1;
        if (v >= ex->flush_lo && v <= hi)
          snprintf(where, sizeof(where), " [it stopped at link %llu of the %d in the chain covering %llu..%llu, so the "
                   "chain was dispatched and died partway]", (unsigned long long)(v - ex->flush_lo + 1), ex->flush_n,
                   (unsigned long long)ex->flush_lo, (unsigned long long)hi);
        else if (v < ex->flush_lo)
          snprintf(where, sizeof(where), " [it is short of the chain covering %llu..%llu, which was handed over and "
                   "never started]", (unsigned long long)ex->flush_lo, (unsigned long long)hi);
        else
          snprintf(where, sizeof(where), " [it is past the last chain (%llu..%llu), so what is missing was reserved "
                   "and never handed over]", (unsigned long long)ex->flush_lo, (unsigned long long)hi);
      }
      // What the driver published, which is worth knowing: if this has not moved, the submission never happened. The
      // engine's own read pointer is deliberately NOT reported. GPGet in the control block read as zero on both rings
      // while both engines were demonstrably running - the copy ring had published 1588 transfers that had plainly
      // happened - so it is not maintained the way the header's "read only" suggests, and the oracle never reads it
      // either. A number that is always zero is not evidence of anything, and printing it invites the reader to
      // conclude "the engine has taken none of it", which is exactly the wrong conclusion drawn from a broken gauge.
      char ring[200] = "";
      for (int qi = 0; qi < 2; qi++) {
        tinynv_queue_t *q = qi ? &ex->g->gsp.copy_q : &ex->g->gsp.compute_q;
        uint32_t get = 0, put = 0;
        uint64_t published = 0;
        tinynv_queue_state(ex->g, q, &get, &put, &published);
        char one[96];
        snprintf(one, sizeof(one), "%s%s ring: %u published, %llu written", qi ? "; " : " [",
                 qi ? "copy" : "compute", put, (unsigned long long)published);
        strncat(ring, one, sizeof(ring) - strlen(ring) - 1);
      }
      strncat(ring, "]", sizeof(ring) - strlen(ring) - 1);
      // And the batches the engine has not finished, oldest first, with what each is waiting for. This is the question
      // the other numbers cannot answer: an acquire for a value nothing will release parks a channel in silence, and it
      // shows up here as a batch whose "waits for" is a number no later batch ever reaches.
      if (ex->nbackwards)
        fprintf(stderr, "tinynv: a timeline slot read backwards %llu times - that is the bug, and everything below is "
                "downstream of it\n", (unsigned long long)ex->nbackwards);
      fprintf(stderr, "tinynv: outstanding batches, oldest first (compute is at %llu):\n", (unsigned long long)v);
      if (ex->ndropped)
        fprintf(stderr, "tinynv:   (%llu later submissions not recorded - the trail holds the oldest outstanding, which "
                "is the one that matters)\n", (unsigned long long)ex->ndropped);
      int shown = 0;
      uint64_t pm_head = 0;
      for (int i = 0; i < ex->ntrail; i++) {
        size_t at = (size_t)i;
        if (ex->trail[at].upto <= v) continue;   // already done
        fprintf(stderr, "tinynv:   #%llu %s cmdbuf %#llx %u dwords, %u chained, reaches %llu",
                (unsigned long long)ex->trail[at].seq, ex->trail[at].copy ? "copy   " : "compute", (unsigned long long)ex->trail[at].va,
                ex->trail[at].dwords, ex->trail[at].links, (unsigned long long)ex->trail[at].upto);
        if (ex->trail[at].acquire)
          fprintf(stderr, ", waits for %llu%s", (unsigned long long)ex->trail[at].acquire,
                  ex->trail[at].acquire > v ? "  <-- NOT YET RELEASED, this channel is parked here" : " (already released)");
        if (ex->trail[at].acquire_other)
          fprintf(stderr, ", and on the other queue for %llu%s", (unsigned long long)ex->trail[at].acquire_other,
                  ex->trail[at].acquire_other > (ex->trail[at].copy ? v : vcopy)
                      ? "  <-- NOT YET RELEASED, this channel is parked here" : " (already released)");
        fprintf(stderr, "\n");

        // The two things that make a ready batch not run, asked of memory rather than guessed at. If the ring entry is
        // not what the driver wrote, the engine was handed something that was never valid work. If the chain head's
        // descriptor no longer checksums to what was written, its bytes were given to something else while it waited -
        // which is the arena reused underneath submitted work, and would be my bug rather than the hardware's.
        tinynv_queue_t *tq = ex->trail[at].copy ? &ex->g->gsp.copy_q : &ex->g->gsp.compute_q;
        uint64_t want = tinynv_ring_entry(ex->trail[at].va, ex->trail[at].dwords);
        uint64_t got = tinynv_ring_entry_read(ex->g, tq, ex->trail[at].slot);
        if (got != want)
          fprintf(stderr, "tinynv:       ring slot %llu holds %#llx, the driver wrote %#llx  <-- THE ENTRY IS WRONG\n",
                  (unsigned long long)ex->trail[at].slot, (unsigned long long)got, (unsigned long long)want);
        else
          fprintf(stderr, "tinynv:       ring slot %llu holds exactly what was written\n",
                  (unsigned long long)ex->trail[at].slot);
        if (ex->trail[at].head_va) {
          uint64_t off = ex->trail[at].head_va - ex->region[AR_DESC].mem.va;
          if (!pm_head && !ex->trail[at].copy) pm_head = off;
          if (off + TINYNV_QMD_BYTES <= ex->region[AR_DESC].size) {
            // Read it from where the engine reads it. Checking the shadow was checking the copy that is never wrong
            // against itself, which is why every stall reported an intact descriptor while the engine was looking at
            // an arena those bytes had never reached.
            uint8_t seen[TINYNV_QMD_BYTES];
            if (ex->arena_vram && !ex->arena_dma)
              nv_rd_block(&ex->g->dev.vram, ex->region[AR_DESC].mem.ranges[0].paddr + off, seen, sizeof(seen));
            else if (ex->arena_vram)
              memcpy(seen, (const uint8_t *)ex->mirror.dma.va + off, sizeof(seen));  // what the engine was handed
            else memcpy(seen, (const uint8_t *)ex->region[AR_DESC].mem.dma.va + off, sizeof(seen));
            uint64_t now_sum = exi_qmd_sum(seen);
            fprintf(stderr, "tinynv:       head descriptor at %#llx %s\n", (unsigned long long)ex->trail[at].head_va,
                    now_sum == ex->trail[at].head_sum ? "is still exactly as written"
                                                      : "HAS CHANGED SINCE IT WAS WRITTEN  <-- the arena was reused under it");
          }
        }
        shown++;
      }
      if (!shown) fprintf(stderr, "tinynv:   none - everything submitted has finished, so what is missing was never submitted\n");
      exi_postmortem_desc(ex, pm_head);
      return tinynv_fail("the engines did not reach %llu within %.1fs (compute is at %llu, copy at %llu): %s%s%s",
                         (unsigned long long)value, seconds, (unsigned long long)v, (unsigned long long)vcopy,
                         what, where, ring);
    }
  }
}

// Waiting for everything means everything, including launches that are built and not yet handed over: those have
// timeline values nothing has been told to release, so waiting without flushing first waits out the whole timeout.
static int idle(tinynv_exec_t *ex, int yield);
int tinynv_exec_idle(tinynv_exec_t *ex) { return idle(ex, 0); }
int tinynv_exec_idle_yield(tinynv_exec_t *ex) { return idle(ex, 1); }
int tinynv_exec_wait_yield(tinynv_exec_t *ex, uint64_t value, double seconds) {
  ex->yield_next = 1;
  int rc = tinynv_exec_wait(ex, value, seconds);
  ex->yield_next = 0;   // also when the wait refused before reading it
  return rc;
}
static int idle(tinynv_exec_t *ex, int yield) {
  // A never-initialised exec has no gpu behind it, and every path below reaches through one - tinynv_exec_wait calls
  // tinynv_submit_ring(ex->g) first thing, which dereferences it. This used to be somebody else's problem to avoid,
  // and on 2026-09-15 the teardown did not avoid it: a refused boot called this on a zeroed struct, faulted inside a
  // signal handler that re-entered the same call, and spun at 98% CPU until SIGKILL - which left the card bus
  // mastering long enough to latch a DART fault, which costs a physical replug. The caller is fixed too. This is here
  // because a function that faults when it could refuse makes its caller's mistake unreadable, and the whole cost of
  // that afternoon was in the unreadability rather than in the mistake.
  if (!ex || !ex->g) return -1;
  // D-H8: held uploads too, not only the chain. A caller about to unmap memory (a failed module load) relies on idle
  // meaning nothing is still to land in it; held bytes would ride the next batch, after the unmap.
  if (exi_flush_held(ex)) return -1;
  // What "everything" is, fixed now: with a yielding wait another thread may submit while this one polls (D-M6), and
  // its work is not covered by this wait.
  uint64_t upto = ex->timeline, ce_upto = ex->ce_reserved;
  // Both channels are tried even when the first fails: a teardown deciding whether the card is quiet needs both answers,
  // and the copy channel's wait must not be skipped because compute timed out.
  int bad = (yield ? tinynv_exec_wait_yield(ex, upto, 30.0) : tinynv_exec_wait(ex, upto, 30.0)) != 0;
  // and the dedicated copy channel's, which is a different counter: "everything" means both
  if (ex->ce_route && exi_ce_wait(ex, ce_upto, 30.0)) bad = 1;
  if (bad) return -1;
  // Cleared only when what was waited for is still everything that was submitted. The verifier's race (needswait.c,
  // 3 of 3): a launch flushed by another thread during the yield was outstanding when this cleared the flag, and the
  // next stream sync then flushed and returned without waiting for it. Work submitted after `upto` keeps it set.
  if (ex->timeline == upto && ex->ce_reserved == ce_upto) ex->needs_wait = 0;
  return 0;
}

// Whether a synchronise has to wait for the engine, or only hand over what has been built.
//
// The driver answers this rather than the caller counting alongside it. A caller mirroring what the driver does can
// drift, and the failure mode of drift is a synchronise that returns while a kernel is still running - a wrong answer
// with no symptom at the place it was caused. Everything that requires completion sets the flag at the point it is
// submitted; only an inline upload does not, because its bytes travel in the command stream.
//
// ...and a launch that has only JOINED the pending chain is submitted by nobody until the next flush, so the flag set at
// submission is still 0 for it. cudaStreamSynchronize takes "0" as "flush and return", which then handed the chain over
// and returned with every kernel in it still to run (copy_overlap, 2026-11-18: four gemms timed as 54 us apiece). A
// pending chain therefore needs a wait too. It may hold the driver's own launches; waiting for those is merely early.
int tinynv_exec_needs_wait(const tinynv_exec_t *ex) { return ex->needs_wait || ex->nchain > 0; }

int tinynv_exec_init(tinynv_gpu_t *g, tinynv_exec_t *ex) {
  memset(ex, 0, sizeof(*ex));
  ex->g = g;
  const char *why_sync = NULL;
  ex->sync = tinynv_exec_sync_mode(getenv("TINYNV_ASYNC"), getenv("TINYNV_SYNC"), &why_sync);
  ex->chain_max = tinynv_exec_chain_depth(getenv("TINYNV_CHAIN_DEPTH"));
  { const char *a = getenv("TINYNV_ARENA_VRAM"); ex->arena_vram = !(a && *a == '0'); }
  // On unless asked otherwise, which is what the oracle does. Off is a one bit experiment against the theory that a
  // prefetched descriptor's resources are reserved before its predecessor has released them.
  { const char *e2 = getenv("TINYNV_CHAIN_PREFETCH"); ex->chain_prefetch = !(e2 && *e2 == '0'); }
  ex->tail_release = tinynv_exec_tail_release(getenv("TINYNV_TAIL_RELEASE"));
  { const char *m = getenv("TINYNV_QMD_MEMBAR"), *i = getenv("TINYNV_QMD_INVALIDATE");
    ex->qmd_membar = tinynv_exec_qmd_membar(m);
    ex->qmd_invalidate = tinynv_exec_qmd_invalidate(i);
    // Named either way, with what decided it. The barrier line is the ordinary one now that "none" is the default;
    // the invalidates are still a measurement knob (dropping them produces wrong output) and say so loudly.
    fprintf(stderr, "libtinynv: non-releasing descriptors end with %s barrier (%s); releasing ones keep the system-scope "
                    "barrier%s\n",
            ex->qmd_membar == TINYNV_QMD_MEMBAR_GPU ? "a gpu-scope" : ex->qmd_membar == TINYNV_QMD_MEMBAR_NONE ? "no" : "a system-scope",
            m && *m ? "TINYNV_QMD_MEMBAR was asked for" : "the default",
            ex->tail_release ? "" : " - and with TINYNV_TAIL_RELEASE=0 every descriptor releases, so the barrier knob changes nothing");
    if (ex->qmd_invalidate != TINYNV_QMD_INVALIDATE_ALL)
      fprintf(stderr, "libtinynv: MEASUREMENT MODE: descriptors invalidate %s on entry (TINYNV_QMD_INVALIDATE=%s was asked "
                      "for) - this produced a WRONG greedy text on 2026-09-19; a diagnostic, not a mode\n",
              ex->qmd_invalidate == TINYNV_QMD_INVALIDATE_CB0 ? "only constant bank 0" : "NOTHING", i && *i ? i : "(unset)"); }
  ex->download_sync_first = tinynv_exec_download_sync_first(getenv("TINYNV_DOWNLOAD_SYNC_FIRST"));
  { const char *e = getenv("TINYNV_SHORT_FIRST_CHAIN");
    ex->short_chain = tinynv_exec_short_chain(e);
    ex->hybrid_delivery = ex->short_chain != 0;
    if (ex->hybrid_delivery)
      fprintf(stderr, "libtinynv: the first chain after a standstill carries %u launches and its descriptors ride in "
                      "the batch (was asked for)\n", ex->short_chain); }

  // Measured 2026-09-18 (TINYNV_DUMP_CMD, see the diagnostic near tinynv_exec's run()): a steady-state MoE decode
  // token's descriptor content is 2.7% different from the token before it - a handful of KV-cache offset/address
  // dwords advancing by a fixed stride, never the launch addresses themselves (ggml-cuda's MoE dispatch expresses
  // expert routing as small on-device buffer content, not as changed kernel addresses). The ring already reuses
  // the same physical address a lap later; this diffs the fresh shadow content against what was last actually
  // sent there and patches only the difference, instead of resending a structurally-fresh full chain every time.
  { const char *e = getenv("TINYNV_DELTA_DELIVERY"), *r = getenv("TINYNV_DELTA_REWIND");
    ex->delta_delivery = tinynv_exec_delta_delivery(e);
    ex->delta_rewind = tinynv_exec_delta_rewind(ex->delta_delivery, r);
    const char *g = getenv("TINYNV_DELTA_GAP"), *a = getenv("TINYNV_DELTA_AGGREGATE_KB");
    ex->delta_gap = tinynv_exec_delta_gap(g);
    ex->delta_aggregate_max = tinynv_exec_delta_aggregate(a);
    // Every knob named with what decided it, the way every other line here is: a sweep is read off these lines,
    // never off what anyone remembers exporting - and a run with an empty environment says "the default" so it can
    // be told from one whose harness is still exporting things.
    if (ex->delta_delivery)
      fprintf(stderr, "libtinynv: AR_DESC delivery patches only what changed since the last lap (%s): runs of dwords, "
                      "merged across gaps of up to %u bytes (%s), up to %u KB of pushbuffer a flush (%s)\n",
              "TINYNV_DELTA_DELIVERY was asked for",
              ex->delta_gap, g && *g ? "TINYNV_DELTA_GAP was asked for" : "the default",
              ex->delta_aggregate_max / 1024u, a && *a ? "TINYNV_DELTA_AGGREGATE_KB was asked for" : "the default");
    else
      fprintf(stderr, "libtinynv: AR_DESC delivery is the full copy every flush (%s; TINYNV_DELTA_DELIVERY=1 patches only "
                      "what changed)\n", e && *e ? "TINYNV_DELTA_DELIVERY=0 was asked for" : "the default");
    if (ex->delta_rewind)
      fprintf(stderr, "libtinynv: the descriptor region starts from the bottom at every standstill, so the delta is "
                      "a launch against its own previous token (%s)\n",
              r && *r ? "TINYNV_DELTA_REWIND was asked for" : "the default");
    else if (ex->delta_delivery)
      // The one combination measured to be a loss: without the rewind a launch is diffed against a different
      // launch of the same kernel and every flush carries ~90 KB of pushbuffer (MoE -44%, 2026-09-19). Said loudly.
      fprintf(stderr, "libtinynv: WARNING: delta delivery WITHOUT the rewind (TINYNV_DELTA_REWIND=0 was asked for) - "
                      "measured 44%% slower on the MoE decode; this is a diagnostic setting, not a mode\n"); }

  { const char *e = getenv("TINYNV_INLINE_PEND");
    ex->inline_pend_max = tinynv_exec_pend_entries(e);
    // Bytes scale with entries rather than being a second knob: the two would otherwise have to be swept together and
    // the interesting variable is how many uploads a step makes, not how big they are.
    // 2 KB an entry since 2026-09-19, when the inline cap grew to 32 KB: at 512 B an entry the 8 KB upload every
    // decode token makes filled the default list on its own and cost a batch of its own each time.
    ex->inline_pend_bytes_max = ex->inline_pend_max * 2048u;
    if (ex->inline_pend_bytes_max > TINYNV_INLINE_PEND_CAP_BYTES)
      ex->inline_pend_bytes_max = TINYNV_INLINE_PEND_CAP_BYTES; }

  { const char *e = getenv("TINYNV_INLINE_UPLOAD");
    ex->inline_upload = tinynv_exec_inline_upload_mode(e);
    // Named like every other mode, with what decided it. A ran the arm and could not show from the log that the knob
    // had taken effect - and a routing that silently never routed looks exactly like a routing that changed nothing:
    // clean, correct and unmoved. That is the same shape as the sensor knob that gated only half of what it claimed,
    // and as TINYNV_TAIL_RELEASE being off while I instrumented the branch it selects away from. Three times in one
    // day is a convention, not a coincidence.
    const char *mx = getenv("TINYNV_INLINE_MAX");
    ex->inline_max = tinynv_exec_inline_max(mx);
    fprintf(stderr, "libtinynv: small host-to-device copies %s (%s)%s\n",
            ex->inline_upload ? "ride in the pushbuffer" : "go to the copy engine",
            e && *e ? "was asked for" : "the default",
            ex->inline_upload ? ", held until the next batch goes out" : "");
    if (ex->inline_upload)
      fprintf(stderr, "libtinynv: up to %u bytes a copy ride that way (%s); larger ones go to the copy engine\n",
              ex->inline_max, mx && *mx ? "TINYNV_INLINE_MAX was asked for" : "the default"); }
  // Where the second window of raw refill pairs opens. The first eight are always the start of a run, which is prefill;
  // 200 is comfortably inside a decode for any run long enough to matter, and a short run simply prints fewer.
  { const char *e = getenv("TINYNV_REFILL_RAW_FROM"); ex->refill_raw_from = e && *e ? strtoull(e, NULL, 10) : 200; }
  { const char *e4 = getenv("TINYNV_NO_CHAIN_DEPS"); ex->no_chain_deps = e4 && *e4 && *e4 != '0'; }
  { const char *e5 = getenv("TINYNV_LAUNCH_PROFILE"); ex->profile = e5 && *e5 && *e5 != '0'; }
  ex->kprof = tinynv_exec_kernel_profile(getenv("TINYNV_KERNEL_PROFILE"));
  ex->ring_async = tinynv_exec_ring_async(getenv("TINYNV_RING_ASYNC"));
  ex->dtod_via_compute = tinynv_exec_dtod_via_compute(getenv("TINYNV_DTOD_VIA_COMPUTE"));
  fprintf(stderr, "libtinynv: device-to-device copies are served by a caller's kernel on the compute queue (%s), so they join "
                  "the launch chain instead of handing it over%s\n",
          ex->dtod_via_compute ? "the default" : "TINYNV_DTOD_VIA_COMPUTE=0: back on the copy engine",
          ex->dtod_via_compute ? "" : " - NOT in effect");
  ex->graph_resident = tinynv_exec_graph_resident(getenv("TINYNV_GRAPH_RESIDENT"));
  { const char *e = getenv("TINYNV_GRAPH_PACE"); ex->graph_pace = e && *e && *e != '0'; }
  if (ex->graph_resident)
    fprintf(stderr, "libtinynv: recorded tokens are kept resident and run as one chain (TINYNV_GRAPH_RESIDENT was asked for)\n");
  if (ex->ring_async)
    fprintf(stderr, "libtinynv: announcements are pipelined (TINYNV_RING_ASYNC was asked for): the fence read is sent with the "
                    "batch and the doorbell rung sixteen launches into the next chain\n");
  ex->keepalive = tinynv_exec_keepalive(getenv("TINYNV_KEEPALIVE"));
  ex->keepalive_us = tinynv_exec_keepalive_us(getenv("TINYNV_KEEPALIVE_US"));
  ex->keepalive_min_kb = tinynv_exec_keepalive_min_kb(getenv("TINYNV_KEEPALIVE_MIN_KB"));
  ex->kprof_skip = tinynv_exec_kernel_profile_skip(getenv("TINYNV_KERNEL_PROFILE_SKIP"));
  // Delivered by the copy engine by default since 2026-09-15, having been the opt-in path for a day and a 62-minute
  // soak: 1,876 requests, 343,160 tokens, 188 greedy probes all identical, no refusals. TINYNV_ARENA_DMA=0 goes back to
  // writing descriptors across the link, for a card or a link where this turns out to be wrong rather than because the
  // default is in doubt.
  const char *why_dma = NULL;
  ex->arena_dma = tinynv_exec_arena_dma(getenv("TINYNV_ARENA_DMA"), ex->arena_vram, &why_dma);
  { const char *e = getenv("TINYNV_STAGE_SINGLE"); ex->stage_single = e && *e && *e != '0'; }
  // The host-memory case is decided inside that call rather than corrected after it, so there is one place that knows
  // when delivery is off and why. It used to be decided twice - set from the environment here, then cleared again
  // below with a message - and two places deciding one thing is how the reason and the value come apart.
  if (!ex->arena_dma && ex->arena_vram)
    fprintf(stderr, "libtinynv: descriptors are written across the link, not delivered by the copy engine (%s)\n",
            why_dma);
  // One line, once, naming the path. Which of the two is running is the first thing to establish about a report of a
  // hang or a dropped card, and asking the reporter to remember what they exported is how that gets established wrong.
  fprintf(stderr, "libtinynv: submitting %s (%s), chaining up to %d launches (%s)\n",
          ex->sync ? "synchronously, every batch waited on" : "asynchronously",
          why_sync, ex->chain_max,
          getenv("TINYNV_CHAIN_DEPTH") && *getenv("TINYNV_CHAIN_DEPTH") ? "TINYNV_CHAIN_DEPTH was asked for"
                                                                       : "the default");
  fprintf(stderr, "libtinynv: the command arena is in %s\n",
          ex->arena_vram ? "video memory" : "host memory (TINYNV_ARENA_VRAM=0 was asked for)");
  if (!ex->chain_prefetch) fprintf(stderr, "libtinynv: chain prefetch is off (TINYNV_CHAIN_PREFETCH=0)\n");
  // Named either way. Per chain is the default since 2026-09-19 (it is what keeps a token's descriptors identical to
  // the last token's for the delta path); per launch is the setting that can locate a stall inside a chain, so a run
  // that hangs is worth repeating with TINYNV_TAIL_RELEASE=0 before reading its wait-failure report.
  { const char *t = getenv("TINYNV_TAIL_RELEASE");
    if (ex->tail_release)
      fprintf(stderr, "libtinynv: releasing once per chain (%s); a stall cannot be located inside a chain this way - "
                      "TINYNV_TAIL_RELEASE=0 releases per launch\n", t && *t ? "TINYNV_TAIL_RELEASE was asked for" : "the default");
    else
      fprintf(stderr, "libtinynv: releasing once per launch (TINYNV_TAIL_RELEASE=0 was asked for)\n"); }
  if (ex->no_chain_deps)
    fprintf(stderr, "libtinynv: *** NOTHING ORDERS ONE KERNEL AGAINST THE NEXT (TINYNV_NO_CHAIN_DEPS) *** every\n"
                    "libtinynv: descriptor is launched independently, so dependent kernels run side by side and any\n"
                    "libtinynv: result from this run is meaningless. It exists to time submission with nothing\n"
                    "libtinynv: waiting on anything. Do not use it to produce numbers anyone will act on.\n");
  // All three are host memory the GPU reads across the bus: the processor writes every one of them, and on a card behind
  // thunderbolt the window onto video memory is far too small to be where the two sides meet.
  if (tinynv_mm_alloc_buffer(&g->mm, SEM_BYTES, 1, 1, 1, 0, 1, &ex->sem)) return -1;
  // The keep-alive's flag: one host page the engine polls and the processor writes, like the timeline's own slots.
  if (ex->keepalive && tinynv_mm_alloc_buffer(&g->mm, 0x1000, 1, 1, 1, 0, 1, &ex->ka_flag)) return -1;
  // TINYNV_KERNEL_PROFILE needs the chain shape it stamps: chained descriptors releasing the timeline at the tail
  // only, so that every other link's first release slot is free for its stamp. The ring is host memory like the
  // timeline's own slots, written by the engine and read here.
  if (ex->kprof) {
    ex->kprof_on = ex->tail_release && !ex->no_chain_deps;
    if (!ex->kprof_on)
      fprintf(stderr, "libtinynv: TINYNV_KERNEL_PROFILE needs chained descriptors releasing at the tail only (the default "
                      "TINYNV_TAIL_RELEASE, no TINYNV_NO_CHAIN_DEPS): not stamping\n");
    else {
      if (tinynv_mm_alloc_buffer(&g->mm, (uint64_t)TINYNV_KPROF_SLOTS * 16, 1, 1, 1, 0, 1, &ex->kring)) return -1;
      ex->kslot = calloc(TINYNV_KPROF_SLOTS, sizeof(*ex->kslot));
      ex->krow = calloc(TINYNV_KPROF_ROWS, sizeof(*ex->krow));
      ex->kindex = malloc((size_t)TINYNV_KPROF_INDEX * sizeof(*ex->kindex));
      if (!ex->kslot || !ex->krow || !ex->kindex) return tinynv_fail("out of memory for the kernel profile");
      for (int i = 0; i < TINYNV_KPROF_INDEX; i++) ex->kindex[i] = -1;
      fprintf(stderr, "libtinynv: kernel profile on: every descriptor releases the engine's clock into a slot of its own "
                      "(%u slots); the first %d windows are not counted; the report is at teardown\n",
              (unsigned)TINYNV_KPROF_SLOTS, ex->kprof_skip);
    }
  }
  // The allocator's zero flag does nothing for host memory - it zeroes through the window onto video memory, which this
  // is not - so the timeline starts as whatever the dext handed over. Every wait in this file is "has the engine reached
  // N yet", so a single non-zero byte here means the first wait returns immediately and nothing is ever really waited
  // for: work would appear to complete before it ran, and the first symptom would be a result read back too early.
  memset(ex->sem.dma.va, 0, (size_t)ex->sem.size);
  // In video memory, where the engine reads a descriptor without crossing the link. That is the difference between a
  // launch costing twenty-nine microseconds and eleven: on the 27B, decode went from 17.9 tokens a second to 45.5, and
  // on the 8B, which is smaller and so more launch-bound still, from about thirty to a hundred and thirty.
  //
  // Host memory remains available as TINYNV_ARENA_VRAM=0. It is not there because this is doubted - it has been through
  // both models, a five-hundred token decode across many wraps, three byte-identical greedy runs, and the synchronous
  // path - but because a card whose window does not reach, or a backend whose block write behaves differently, would
  // otherwise have nowhere to go.
  // How big the descriptor region is, and it is a different question in each mode. When the processor writes it, it has
  // to live in the window onto video memory, and that window is 256 MB with the boot's own reserve already inside it -
  // so a few megabytes is all there is. When the copy engine delivers it, the processor never touches it, so it comes
  // from plain video memory and the only thing bounding it is the host memory its shadow and mirror cost beside it.
  //
  // That is worth paying. The wrap is the last thing on this path that stops to wait, and an hour of real serving spent
  // 14.5% of itself draining, at 150,297 wraps of a 3.5 MB region. Sixty-four megabytes is eighteen times fewer.
  uint64_t desc_bytes = CMD_BYTES - CMD_REGION_BYTES;
  if (ex->arena_dma) {
    desc_bytes = (uint64_t)DESC_MB_DEFAULT << 20;
    const char *e = getenv("TINYNV_DESC_MB");
    if (e && *e) { long mb = atol(e); if (mb >= 1 && mb <= 1024) desc_bytes = (uint64_t)mb << 20; }
  }
  ex->region[AR_DESC].size = desc_bytes;
  ex->region[AR_CMD].size = CMD_REGION_BYTES;
  // tinynv_delta_span_t holds AR_DESC offsets in 32 bits. TINYNV_DESC_MB stops at 1024 today, so this cannot trip;
  // it is here so that the day the region can be bigger, the refusal names the reason instead of a patch landing
  // 4 GB short of where it was meant to.
  if (ex->region[AR_DESC].size > 0xffffffffull)
    return tinynv_fail("a %llu byte descriptor region is past what delta delivery's 32-bit offsets can address",
                       (unsigned long long)ex->region[AR_DESC].size);

  if (ex->arena_vram) {
    // Only what the processor still writes has to be reachable through the window: command buffers always, descriptors
    // only when the copy engine is not delivering them.
    uint64_t visible = CMD_REGION_BYTES + (ex->arena_dma ? 0 : desc_bytes);
    if (tinynv_mm_reserve_cpu_region(&g->mm, visible + (1u << 20))) return -1;
    if (tinynv_mm_alloc_buffer(&g->mm, CMD_REGION_BYTES, 0, 1, 1, 1, 0, &ex->region[AR_CMD].mem)) return -1;
    if (tinynv_mm_alloc_buffer(&g->mm, desc_bytes, 0, ex->arena_dma ? 0 : 1, 1, 1, 0, &ex->region[AR_DESC].mem))
      return -1;
    for (int r = 0; r < 2; r++)
      if (!(ex->region[r].shadow = calloc(1, (size_t)ex->region[r].size)))
        return tinynv_fail("out of memory for a %llu byte scratch shadow", (unsigned long long)ex->region[r].size);
    if (ex->delta_delivery &&
        !(ex->region[AR_DESC].last_delivered = calloc(1, (size_t)ex->region[AR_DESC].size)))
      return tinynv_fail("out of memory for a %llu byte last-delivered mirror",
                         (unsigned long long)ex->region[AR_DESC].size);
  } else {
    if (tinynv_mm_alloc_buffer(&g->mm, CMD_REGION_BYTES, 1, 1, 1, 0, 1, &ex->region[AR_CMD].mem)) return -1;
    if (tinynv_mm_alloc_buffer(&g->mm, desc_bytes, 1, 1, 1, 0, 1, &ex->region[AR_DESC].mem)) return -1;
  }
  ex->region[AR_DESC].next = ex->region[AR_CMD].next = 0;
  // Tell the crash witness about the buffers this driver holds for the life of the device. Recording them once here
  // rather than on each write keeps the launch path free of a store, and it answers the question a per-write list
  // cannot: whether a faulting address is inside something of ours at all.
  for (int r = 0; r < 2; r++) {
    tinynv_note_host_region(ex->region[r].shadow, (size_t)ex->region[r].size,
                            r == AR_DESC ? "descriptor shadow" : "command shadow");
    tinynv_note_host_region(ex->region[r].mem.dma.va, (size_t)ex->region[r].mem.dma.size,
                            r == AR_DESC ? "descriptor region (host memory)" : "command region (host memory)");
  }

  for (int i = 0; i < 2; i++)
    if (tinynv_mm_alloc_buffer(&g->mm, STAGE_BYTES, 1, 1, 1, 0, 0, &ex->stage[i])) return -1;
  // The allocator reports failure by returning, so a NULL host mapping here is a SUCCESSFUL allocation that came back
  // without one - a different fault, and one that used to travel all the way to a memcpy to address zero in
  // tinynv_exec_upload. Said here, where the cause still is.
  if (!ex->stage[0].dma.va || !ex->stage[1].dma.va)
    return tinynv_fail("a copy staging buffer was allocated (gpu va %#llx, %llu bytes) but came back with no host "
                       "mapping, so nothing can be staged through it",
                       (unsigned long long)ex->stage[0].va, (unsigned long long)ex->stage[0].size);
  fprintf(stderr, "libtinynv: two copy staging buffers ready on exec %p: gpu va %#llx and %#llx, %llu bytes each\n",
          (void *)ex, (unsigned long long)ex->stage[0].va, (unsigned long long)ex->stage[1].va,
          (unsigned long long)ex->stage[0].size);
  for (int i = 0; i < 2; i++)
    tinynv_note_host_region(ex->stage[i].dma.va, (size_t)ex->stage[i].dma.size, "copy staging buffer");
  // Laid out at the descriptor region's own offsets, so a dirty span copies to the place it came from and no mapping
  // arithmetic exists anywhere to get wrong. One allocation whose base does not move for the life of the device, which
  // is also what lets phase 2 bind an aperture to it once rather than renegotiating whenever it grows.
  if (ex->arena_dma && tinynv_mm_alloc_buffer(&g->mm, desc_bytes, 1, 1, 1, 0, 0, &ex->mirror)) return -1;
  tinynv_note_host_region(ex->mirror.dma.va, (size_t)ex->mirror.dma.size, "descriptor mirror");
  if (ex->arena_dma)
    // Naming what decided it, not just the knob. "(TINYNV_ARENA_DMA)" read as "you asked for this" on every line it
    // ever printed, which was true while it was opt-in and stopped being true the moment it became the default - and a
    // run started with no environment at all is exactly the run where that distinction is the thing being checked.
    fprintf(stderr, "libtinynv: descriptors are delivered by the copy engine (%s), not written across the link by the "
                    "processor; TINYNV_ARENA_DMA=0 goes back\n", why_dma);

  // Each engine is told which class it runs and, for the compute engine, where local and shared memory appear. Until
  // this batch has been through, the engines will not run anything: an unbound subchannel faults on the first method.
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &g->gsp.compute_q, 64, &c, &va)) return -1;
  if (tinynv_cmd_set_object(&c, 1, g->dev.class_compute)) return -1;
  if (tinynv_cmd_shader_window(&c, 0, TINYNV_LOCAL_WINDOW)) return -1;
  if (tinynv_cmd_shader_window(&c, 1, TINYNV_SHARED_WINDOW)) return -1;
  if (exi_run(ex, &g->gsp.compute_q, &c, va)) return -1;

  if (exi_batch_begin(ex, &g->gsp.copy_q, 40, &c, &va)) return -1;
  if (tinynv_cmd_set_object(&c, 4, g->dev.class_dma_copy)) return -1;
  if (exi_run(ex, &g->gsp.copy_q, &c, va)) return -1;
  // the engines must be bound before anything is built on them, and this happens once
  if (tinynv_exec_idle(ex)) return -1;

  // MAKE VIDEO MEMORY MATCH last_delivered, which is calloc'd: the delta delivery skips every byte the shadow agrees
  // with it on, so it assumes the descriptor region starts zeroed. A cold power-on scrubs video memory and that holds.
  // An open after an unload (TINYNV_UNLOAD=1 on a chain-of-trust card, 2026-09-30) finds the previous run's descriptors
  // still there: the skipped zero bytes stayed stale, the copy engine faulted, and at the SAME launch (976) every time,
  // because the two runs built identical chains. One copy of zeroes at open, once.
  if (ex->arena_dma && ex->region[AR_DESC].last_delivered) {
    uint64_t n = ex->region[AR_DESC].size < ex->mirror.size ? ex->region[AR_DESC].size : ex->mirror.size;
    memset(ex->mirror.dma.va, 0, (size_t)n);
    if (tinynv_exec_copy(ex, ex->region[AR_DESC].mem.va, ex->mirror.va, n) || tinynv_exec_idle(ex)) return -1;
    fprintf(stderr, "libtinynv: descriptor region zeroed at open (%llu MB), so the delta baseline is true on a warm card\n",
            (unsigned long long)(n >> 20));
  }
  if (tinynv_exec_ce_route_init(ex)) return -1;

  ex->ready = 1;
  return 0;
}

// D-H4: the card-facing half of tinynv_exec_fini - the keep-alive released, the profile read and reported, a recording
// abandoned - and nothing freed. The exit teardown calls only this: the exec's memory (the semaphore, the staging
// buffers, the arena, the rings' command buffers) is memory the engine may still reach until bus mastering is confirmed
// off, and the process is ending, so it is left to the session's end, where the owner (icudad) clears bus mastering
// before anything is released.
void tinynv_exec_put_down(tinynv_exec_t *ex) {
  // Everything submitted has been waited for by the caller (tinynv.c idles before this), so the last chain's tail can
  // be read now along with anything else still in the ring.
  // A keep-alive still spinning is let go and waited for here: the caller's idle before this deliberately ignored it.
  if (ex->ka_pending) { tinynv_exec_keepalive_release(ex, 1); tinynv_exec_wait(ex, ex->ka_value, 2.0); }
  if (ex->kprof_on) { exi_kprof_harvest(ex, ~0ull, 2); exi_kprof_report(ex); }
  // Under the profile, the trail's last 128 submissions in order: a token's worth of batches by queue, size and links,
  // which is the only place the batch count a token pays can be read off directly.
  if (ex->profile && ex->nhist) {
    uint32_t n = ex->nhist < 128 ? ex->nhist : 128, start = ex->nhist < 128 ? 0 : ex->nhist % 128;
    fprintf(stderr, "libtinynv: the last %u submissions in order (queue:dwords/links) -", n);
    for (uint32_t i = 0; i < n; i++) {
      uint32_t k = (start + i) % 128;
      fprintf(stderr, "%s%s:%u/%u", i % 16 ? " " : "\nlibtinynv:   ", ex->hist[k].copy ? "copy" : "comp", ex->hist[k].dwords, ex->hist[k].links);
    }
    fprintf(stderr, "\n");
  }
  if (ex->graph_records)
    fprintf(stderr, "libtinynv: %llu tokens recorded as resident chains, replayed %llu times under one announcement each\n",
            (unsigned long long)ex->graph_records, (unsigned long long)ex->graph_replays);
  if (ex->profile && ex->graph_records) {
    fprintf(stderr, "libtinynv:   resident chains, engine clock, chain k's end minus chain k-1's (the hand-over plus the chain):");
    for (int k = 1; k < TINYNV_GRAPH_CHAINS; k++)
      if (ex->graph_chain_n[k]) fprintf(stderr, "%s%d: %.0f us (%llu)", k % 6 == 1 ? "\nlibtinynv:     " : "  ", k,
                                        (double)ex->graph_chain_ns[k] / 1e3 / (double)ex->graph_chain_n[k], (unsigned long long)ex->graph_chain_n[k]);
    fprintf(stderr, "\n");
  }
  if (ex->rec) { ex->rec->failed = 1; tinynv_graph_rec_t *r = ex->rec; ex->rec = NULL; tinynv_exec_graph_free(ex, r); }
  if (ex->nsubmit)
    fprintf(stderr, "libtinynv: %llu batches submitted: %llu launch chains, %llu other compute batches, %llu copy-engine batches\n",
            (unsigned long long)ex->nsubmit, (unsigned long long)ex->nsubmit_kind[0], (unsigned long long)ex->nsubmit_kind[1],
            (unsigned long long)ex->nsubmit_kind[2]);
  if (ex->ka_launched)
    fprintf(stderr, "libtinynv: keep-alive launched %llu times after a synchronisation; released %llu by the next chain's "
                    "hand-over, %llu by a wait\n", (unsigned long long)ex->ka_launched,
            (unsigned long long)ex->ka_released_chain, (unsigned long long)ex->ka_released_wait);
  // One line, and only when it happened, because a wrap is a stall and a run that paid several wants to know without
  // having to have asked in advance.
  if (ex->wraps[AR_DESC] || ex->wraps[AR_CMD] || ex->seg_waits)
    fprintf(stderr, "\ntinynv: scratch came round %llu times in the descriptor region and %llu in the command buffer; "
                    "%llu of the pieces reused were still in use, costing %.2f ms of waiting in total\n",
            (unsigned long long)ex->wraps[AR_DESC], (unsigned long long)ex->wraps[AR_CMD],
            (unsigned long long)ex->seg_waits, (double)ex->wrap_wait_ns / 1e6);
  // OUTSIDE the profile, deliberately. It was inside it, which would have been useless for exactly the run that
  // needed it: A's inline arm is a CORRECTNESS experiment - op-verify and a byte-identical text - and nobody runs
  // those with a launch profile on. A count that only appears when you were already measuring cannot answer "was the
  // knob in effect", which is the one question it exists for.
  if (ex->hybrid_n)
    fprintf(stderr, "libtinynv: %llu descriptor deliveries rode in the compute batch instead of crossing on the copy "
                    "engine.\n", (unsigned long long)ex->hybrid_n);
  if (ex->delta_n || ex->delta_skip_n || ex->delta_full_n)
    fprintf(stderr, "libtinynv: delta delivery patched %llu flushes (%llu patches, %llu bytes genuine, %llu bytes of "
                    "pushbuffer with headers, %.1f KB a flush; %llu launches went as their one envelope), skipped %llu "
                    "with nothing changed, and %llu fell back full because the flush's patches did not fit the "
                    "budget.\n",
            (unsigned long long)ex->delta_n, (unsigned long long)ex->delta_span_n, (unsigned long long)ex->delta_bytes,
            (unsigned long long)ex->delta_pb_bytes,
            ex->delta_n ? (double)ex->delta_pb_bytes / 1024.0 / (double)ex->delta_n : 0.0,
            (unsigned long long)ex->delta_collapse_n, (unsigned long long)ex->delta_skip_n,
            (unsigned long long)ex->delta_full_n);
  if (ex->delta_rewind_n)
    fprintf(stderr, "libtinynv: the descriptor region was started from the bottom at %llu standstills "
                    "(TINYNV_DELTA_REWIND).\n", (unsigned long long)ex->delta_rewind_n);
  if (ex->ce_n)
    fprintf(stderr, "libtinynv: %llu bulk upload chunks (%.1f MB) went to the dedicated copy channel (TINYNV_CE_ROUTE); "
                    "%llu of them first waited on the host for the compute they follow.\n",
            (unsigned long long)ex->ce_n, (double)ex->ce_bytes / 1e6, (unsigned long long)ex->ce_gfx_waits);
  if (ex->inline_n || ex->upload_ce_n)
    fprintf(stderr, "libtinynv: %llu host-to-device copies rode in the pushbuffer (%llu bytes) and %llu went to the "
                    "copy engine.\n           Held list (%u entries, %u bytes): %llu rode in a batch already going "
                    "out, %llu overflowed onto work\n           already pending, %llu overflowed with nothing pending "
                    "and cost a batch of their own.\n           Only the LAST number is the win being given back; a "
                    "large one means the list wants to be bigger.\n",
            (unsigned long long)ex->inline_n, (unsigned long long)ex->inline_bytes,
            (unsigned long long)ex->upload_ce_n, ex->inline_pend_max, ex->inline_pend_bytes_max, (unsigned long long)ex->inline_batches_saved,
            (unsigned long long)ex->inline_rode_flush_n, (unsigned long long)ex->inline_forced_n);
  if (ex->up_calls) {
    static const char *const edge[8] = {"<64K", "<256K", "<1M", "<4M", "<16M", "<64M", "<256M", ">=256M"};
    fprintf(stderr, "libtinynv: bulk uploads: %llu calls in %llu chunks. The compute engine was BUSY for %llu of "
                    "them and IDLE for %llu (%.1f%% busy), with %llu more during weight load (compute idle by "
                    "definition, not counted).\n           A copy can only be overlapped with compute that is in "
                    "flight, so the busy share is the ceiling on what a second copy channel could ever "
                    "win.\n           Spent: %.3f s host memcpy, %.3f s build+submit, %.3f s waiting for the card "
                    "(%.3f s total).\n           Call sizes:",
            (unsigned long long)ex->up_calls, (unsigned long long)ex->up_chunks, (unsigned long long)ex->up_busy_n,
            (unsigned long long)ex->up_idle_n,
            (ex->up_busy_n + ex->up_idle_n) ? 100.0 * (double)ex->up_busy_n / (double)(ex->up_busy_n + ex->up_idle_n) : 0.0,
            (unsigned long long)ex->up_load_chunks,
            ex->up_memcpy_s, ex->up_submit_s, ex->up_wait_s,
            ex->up_memcpy_s + ex->up_submit_s + ex->up_wait_s);
    for (int i = 0; i < 8; i++) if (ex->up_hist[i]) fprintf(stderr, " %s=%llu", edge[i], (unsigned long long)ex->up_hist[i]);
    fprintf(stderr, "\n           Staging buffers: the upload rotation waited on %llu of %llu claims; the four "
                    "callers that share buffer 0\n           (download, zero, fill, kernel-download) waited on %llu "
                    "of %llu. A high second number is the cost of sharing.\n",
            (unsigned long long)ex->claim_up_blocked, (unsigned long long)ex->claim_up_n,
            (unsigned long long)ex->claim_ext_blocked, (unsigned long long)ex->claim_ext_n);
  }

  if (ex->profile && ex->prof_n[PROF_LAUNCH]) {
    uint64_t L = ex->prof_n[PROF_LAUNCH];
    fprintf(stderr, "libtinynv: where the processor's time went, per launch, over %llu launches\n",
            (unsigned long long)L);
    for (int i = 0; i <= PROF_RING; i++)
      fprintf(stderr, "libtinynv:   %-46s %7.2f us  (%llu calls)\n", exi_prof_name[i],
              (double)ex->prof_ns[i] / 1e3 / (double)L, (unsigned long long)ex->prof_n[i]);
    // The two wait lines are per launch like everything above, so they can be added to the others and compared against
    // what a launch is actually allowed to cost. That comparison is the point: if building a launch is a fraction of
    // the budget and standing still is most of it, then no amount of faster submission changes the answer.
    for (int i = PROF_WAIT; i <= PROF_BLOCKED; i++)
      fprintf(stderr, "libtinynv:   %-46s %7.2f us  (%llu calls)\n", exi_prof_name[i],
              (double)ex->prof_ns[i] / 1e3 / (double)L, (unsigned long long)ex->prof_n[i]);
    double named = (double)(ex->prof_ns[PROF_FLUSH]);
    double rest_of_flush = named - (double)(ex->prof_ns[PROF_PUSH] + ex->prof_ns[PROF_SUBMIT] + ex->prof_ns[PROF_POLL] + ex->prof_ns[PROF_RING]);
    fprintf(stderr, "libtinynv:   %-46s %7.2f us\n", "  of which everything else in a flush",
            rest_of_flush / 1e3 / (double)L);
    fprintf(stderr, "libtinynv:   %-46s %7.2f us\n", "building a launch, outside any flush",
            (double)(ex->prof_ns[PROF_LAUNCH] - ex->prof_ns[PROF_FLUSH]) / 1e3 / (double)L);
    // And the summary that answers the question, stated as a share rather than left to be worked out. The host is
    // either the thing holding this up or it is not, and the two numbers that decide it are how much of a launch it
    // spends working and how much it spends stopped.
    {
      double work = (double)ex->prof_ns[PROF_LAUNCH] / 1e3 / (double)L;
      double stopped = (double)ex->prof_ns[PROF_BLOCKED] / 1e3 / (double)L;
      fprintf(stderr, "libtinynv:   so per launch the processor spends %.2f us building and %.2f us stopped waiting "
                      "for the engine;\n", work, stopped);
      fprintf(stderr, "libtinynv:   %llu of %llu waits had to stand still, and everything above is host time - the rest "
                      "of a launch is the engine working.\n",
              (unsigned long long)ex->prof_n[PROF_BLOCKED], (unsigned long long)ex->prof_n[PROF_WAIT]);
    }
    // The engine's own account of the refill, which is the only part of a synchronisation neither side was measuring.
    for (unsigned i = 0; i < ex->refill_raw_n; i++)
      fprintf(stderr, "libtinynv:   refill %u raw: tail %llu  head %llu  (head-tail %lld ns)  report payload %llu, "
                      "timeline %llu, copy-end %llu, reached %llu, copy-start %llu%s\n", i,
              (unsigned long long)ex->refill_raw[i][0], (unsigned long long)ex->refill_raw[i][1],
              (long long)(ex->refill_raw[i][1] - ex->refill_raw[i][0]),
              (unsigned long long)ex->refill_raw[i][2], (unsigned long long)ex->refill_raw[i][3],
              (unsigned long long)ex->refill_raw[i][4], (unsigned long long)ex->refill_raw[i][5],
              (unsigned long long)ex->refill_raw[i][6],
              ex->refill_raw[i][2] == ex->refill_raw[i][3]
                  ? "  (payload is the compute queue's last value)"
                  : "  (payload is NOT the compute queue's last value)");
    if (ex->refill_host_n)
      fprintf(stderr, "libtinynv:   and on the host's own clock the same gap took %.1f us, of which %.1f us was inside "
                      "this driver\n            building launches - the rest is the caller between one token and the "
                      "next (%llu measured).\n",
              (double)ex->refill_host_ns / 1e3 / (double)ex->refill_host_n,
              (double)ex->refill_build_ns / 1e3 / (double)ex->refill_host_n,
              (unsigned long long)ex->refill_host_n);
    if (ex->refill_period_n)
      fprintf(stderr, "libtinynv:   head to head, every refill: %.1f us across %llu - includes prefill and warm-up, "
                      "whose spacing is not a token.\n",
              (double)ex->refill_period_ns / 1e3 / (double)ex->refill_period_n,
              (unsigned long long)ex->refill_period_n);
    if (ex->refill_period_dec_n)
      fprintf(stderr, "libtinynv:   head to head, DECODE ONLY: %.1f us across %llu - one token as the card times it, "
                      "and the number\n            to hold everything else against: it cannot be shrunk by moving a "
                      "stamp, which the intervals above can.\n",
              (double)ex->refill_period_dec_ns / 1e3 / (double)ex->refill_period_dec_n,
              (unsigned long long)ex->refill_period_dec_n);
    else if (ex->refill_period_n)
      fprintf(stderr, "libtinynv:   (no decode-window periods: the run ended before refill %llu, so the line above is "
                      "all there is)\n", (unsigned long long)ex->refill_raw_from);
    if (ex->refill_copy_n)
      fprintf(stderr, "libtinynv:   %.1f us of that was the copy engine still working after the last kernel retired - "
                      "the logits\n            going back to the host, which is work rather than latency (%llu "
                      "measured).\n",
              (double)ex->refill_copy_ns / 1e3 / (double)ex->refill_copy_n,
              (unsigned long long)ex->refill_copy_n);
    // NOT "transferring", which is what this said until A measured it at 2 us on every single refill. The copy's
    // LAUNCH_DMA moves its data asynchronously to the methods that follow it, and neither of these stamps waits for
    // it - so the pair brackets the two stamps' own spacing and nothing else. The second number is kept because it is
    // evidence about the copy engine's method throughput, and renamed because calling it the transfer made a 2 us
    // reading look like a measurement of a 993 KB copy. Timing the transfer needs a release that waits for it.
    if (ex->refill_cstart_n)
      fprintf(stderr, "libtinynv:   of that, %.1f us before the copy engine reached the copy batch, then %.1f us to "
                      "the next stamp\n            (NOT the transfer: nothing here waits for it) (%llu measured).\n",
              (double)ex->refill_cwait_ns / 1e3 / (double)ex->refill_cstart_n,
              (double)ex->refill_crun_ns / 1e3 / (double)ex->refill_cstart_n,
              (unsigned long long)ex->refill_cstart_n);
    if (ex->refill_reach_n)
      fprintf(stderr, "libtinynv:   of which %.1f us before the engine reached the batch and %.1f us with the batch "
                      "reached but\n            held at its acquire - the copy engine delivering this batch's "
                      "descriptors (%llu measured).\n",
              (double)ex->refill_reach_ns / 1e3 / (double)ex->refill_reach_n,
              (double)ex->refill_acq_ns / 1e3 / (double)ex->refill_reach_n,
              (unsigned long long)ex->refill_reach_n);
    if (ex->refill_submit_n)
      fprintf(stderr, "libtinynv:   and %.1f us had passed when that batch was actually handed over, so the engine took "
                      "the\n            remaining %.1f us to start work already on its ring (%llu measured).\n",
              (double)ex->refill_submit_ns / 1e3 / (double)ex->refill_submit_n,
              (double)ex->refill_ns / 1e3 / (double)(ex->refill_n ? ex->refill_n : 1) -
                  (double)ex->refill_submit_ns / 1e3 / (double)ex->refill_submit_n,
              (unsigned long long)ex->refill_submit_n);
    if (ex->refill_asked)
      fprintf(stderr, "libtinynv:   %llu stalls asked to be measured, %llu got a head timestamp, %llu were paired - so "
                      "the average below\n            is over that last group, not over every stall.\n",
              (unsigned long long)ex->refill_asked, (unsigned long long)ex->refill_armed_n,
              (unsigned long long)(ex->refill_n + ex->refill_bad));
    if (ex->refill_stuck)
      fprintf(stderr, "libtinynv:   the tail timestamp did not advance on %llu refills - the report being read is not "
                      "the one\n            the finished work wrote, so nothing below is a measurement of idleness.\n",
              (unsigned long long)ex->refill_stuck);
    if (ex->refill_bad)
      fprintf(stderr, "libtinynv:   %llu refill measurements were discarded as not physical (zero, or over 100 ms). If "
                      "that is most\n            of them the two timestamps are not on the same clock and the average "
                      "below means nothing.\n", (unsigned long long)ex->refill_bad);
    if (ex->refill_n)
      fprintf(stderr, "libtinynv:   the engine sat idle %.1f us on average across %llu refills (worst %.1f us), which "
                      "is its own clock\n            between finishing a batch and starting the one the host built "
                      "after standing still.\n",
              (double)ex->refill_ns / 1e3 / (double)ex->refill_n, (unsigned long long)ex->refill_n,
              (double)ex->refill_max_ns / 1e3);
    fprintf(stderr, "libtinynv: the profile costs two clock reads per phase and about 1%% of a launch; it is measuring\n"
                    "libtinynv: itself as well as the driver, so read the shares rather than the absolute total.\n");
  }
}

// Everything: the card-facing half, then every mapping and host structure given back. Only for an exec whose engine is
// known to be finished with all of it (D-H4); the exit teardown does not call this.
void tinynv_exec_fini(tinynv_exec_t *ex) {
  tinynv_exec_put_down(ex);
  tinynv_vmap_free(&ex->g->mm, &ex->slm);
  for (int i = 0; i < 2; i++) tinynv_vmap_free(&ex->g->mm, &ex->stage[i]);
  if (ex->mirror.size) tinynv_vmap_free(&ex->g->mm, &ex->mirror);
  for (int r = 0; r < 2; r++) {
    if (ex->region[r].mem.size) tinynv_vmap_free(&ex->g->mm, &ex->region[r].mem);
    free(ex->region[r].shadow);
    free(ex->region[r].last_delivered);
  }
  tinynv_vmap_free(&ex->g->mm, &ex->sem);
  if (ex->ce_cmd.size) tinynv_vmap_free(&ex->g->mm, &ex->ce_cmd);
  if (ex->kring.size) tinynv_vmap_free(&ex->g->mm, &ex->kring);
  for (int i = 0; i < ex->graph_pool_n; i++) { tinynv_vmap_free(&ex->g->mm, &ex->graph_pool[i].mem); tinynv_vmap_free(&ex->g->mm, &ex->graph_pool[i].mirror); }
  if (ex->ka_flag.size) tinynv_vmap_free(&ex->g->mm, &ex->ka_flag);
  free(ex->kslot);
  free(ex->krow);
  free(ex->kindex);
  memset(ex, 0, sizeof(*ex));
}
