// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: batches: the arena regions, arena(), batch_begin, submit_batch, run, push_shadow. The only file that stages or rings.
#include "exec_internal.h"


// Scratch the GPU reads: command buffers, and the kernel descriptors that go with them. Two regions, one writer each,
// bump allocated, recycled a piece at a time when the bump reaches the top. Video memory by default now rather than
// host memory - the copy engine delivers the descriptors, so nothing but the engine reads them where they live.
//
// It is an arena rather than an allocation per use, and that is not an optimisation. Host memory the GPU can read is
// mapped by the dext, which allows 128 mappings per connection and **never gives one back** - freeing releases the
// pages and leaves the slot used. A descriptor allocated per launch would therefore work for 128 launches and then stop,
// which is a fault a test that launches a few times cannot find. Session A found the same cliff from the shim's side.
//
// Coming round is safe because it waits, and what it waits for is in arena.c: the piece being reused, and nothing else.
// It used to be safe because every batch outstanding was waited on, which is no longer true, and the difference
// between those two sentences is this whole file's change.

// Whether an allocation fits without the region having to start again from the bottom. Callers that hold a chain use
// this to flush before they allocate, because coming round with a built-but-unsubmitted descriptor in the region would
// hand its bytes to something else - arena() refuses that outright, so this is how a caller avoids reaching it.
//
// It asks the allocator rather than working it out, and that is the point of the line. This used to be a second copy
// of the placement arithmetic, and a second copy is the shape that drifts: the copy in arena.c is driven by a test and
// this one was not, so had they diverged the test would have gone on passing while the callers of THIS one decided
// wrongly whether they needed to flush.
int exi_arena_fits(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align) {
  int wrap = 0;
  tinynv_arena_place(&ex->region[r], bytes, align, &wrap);
  return !wrap;
}

// Push what has been built since the last push into video memory. The engine reads descriptors from there, so bytes
// that are only in the shadow are bytes the engine will not see - it reads whatever the arena held before.
// D-H3: the writes are posted and return no status of their own; a write the transport did not make latches the session
// (nv_io.h), so the latch read afterwards is this function's status. A push that did not land must not be followed by a
// ring entry, or the engine fetches whatever bytes the recycled arena held before.
static int push_shadow(tinynv_exec_t *ex) {
  if (!ex->arena_vram) return 0;
  // Two spans rather than one, and that is required rather than tidy: allocations are consecutive within a region and
  // are not consecutive across them, so a single span covering both would push everything between - which, with the
  // regions megabytes apart, is most of the arena.
  for (int r = 0; r < 2; r++) {
    // In DMA mode the descriptor span is delivered by the copy engine at the flush and its span is cleared there, so
    // there is nothing here to write. Command buffers still come this way and must: the engine fetches a command
    // buffer to find the acquire inside it, so the acquire cannot be what protects it, and it has to be present before
    // the engine is told about it at all.
    if (ex->arena_dma && r == AR_DESC) continue;
    if (ex->region[r].dirty_hi <= ex->region[r].dirty_lo) continue;
    nv_wr_block(&ex->g->dev.vram, ex->region[r].mem.ranges[0].paddr + ex->region[r].dirty_lo,
                ex->region[r].shadow + ex->region[r].dirty_lo,
                (size_t)(ex->region[r].dirty_hi - ex->region[r].dirty_lo));
    ex->region[r].dirty_lo = ex->region[r].dirty_hi = 0;
    if (nv_dead(ex->g->dev.pci)) return tinynv_fail_xport(ex->g->dev.pci, ICD_ELOST, "pushing the command shadow to video memory");
  }
  return 0;
}

void *exi_arena(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align, uint64_t *va) {
  tinynv_exec_region_t *rg = &ex->region[r];
  int wrap = 0;
  uint64_t off = tinynv_arena_place(rg, bytes, align, &wrap);
  if (wrap) {
    // Coming round hands back scratch an engine may still be reading. It must not happen while a chain is pending:
    // those descriptors live in this region and nothing has been told to run them yet, so no wait would cover them and
    // the rewind would give their bytes away.
    //
    // That guard used to be a partial check, and the gap cost six hardware runs: flush() zeroes the chain count and
    // then allocates its own command buffer, so when THAT allocation wrapped, the count was already zero and the reset
    // went ahead under descriptors built moments earlier. With a region each, flush's command buffer can no longer
    // reach the descriptors, so the check now covers every wrap that could reach them. It still has to exist - the
    // descriptors are live and nothing has been told to run them - but it is no longer the only thing standing between
    // us and that bug.
    if (r == AR_DESC && ex->nchain) {
      tinynv_fail("scratch wrapped with %d launches still unsubmitted", ex->nchain);
      return NULL;
    }
    // Push before rewinding, not after: whatever was built in the shadow and not yet sent still has to reach video
    // memory, and the rewind is about to hand those bytes to something else.
    push_shadow(ex);
    if (tinynv_exec_flush(ex)) return NULL;

    // The timeline restarts here, and this is the only place it safely can - but now only when it has to.
    //
    // It is a 32-bit counter because the copy engine's release is one word, and it advances once per launch - about a
    // hundred and thirty thousand a second while generating - so four billion is nine hours of continuous work rather
    // than the "nothing will reach it" the comment beside the limit used to claim. A server left running overnight
    // reaches it and every wait afterwards refuses.
    //
    // Restarting means saying that no value anybody still holds matters, and the only way to be sure of that is to
    // stand still: every outstanding batch finished, the slots zeroed with nothing left to write them. That used to be
    // free, because coming round drained the region anyway. It is not free now - the whole point of recycling in
    // pieces is that coming round no longer waits for everything - so it is taken on the counter's terms instead of
    // the region's, near the ceiling rather than every lap. In between the counter simply keeps climbing, which is
    // what it is for.
    if (r == AR_DESC && ex->reserved > TINYNV_EXEC_REBASE_AT) {
      double t0 = exi_now();
      if (tinynv_exec_idle(ex)) return NULL;
      ex->wrap_wait_ns += (uint64_t)((exi_now() - t0) * 1e9);
      ex->reserved = ex->timeline = 0;
      ex->q_last[0] = ex->q_last[1] = 0;
      ex->sem_high[0] = ex->sem_high[1] = 0;
      ex->last_q = NULL;                       // nothing to order the next batch against; it is all finished
      ex->ntrail = 0;                          // the trail's values are absolute and would now read as the future
      ex->flush_lo = ex->flush_n = 0;
      // And so would these. They are the whole reason the restart has to be taken from a standstill: a piece still
      // holding last lap's value would, after the counter moved under it, be asked to wait for a number the engine
      // will not reach for hours.
      for (int i = 0; i < 2; i++) memset(ex->region[i].seg_value, 0, sizeof ex->region[i].seg_value);
      // The lap position is deliberately left alone. Setting it to "everything entered" was here, on the grounds that
      // an idle leaves nothing to wait for - which is true, and is not the reason it was safe. The rewind below runs
      // in the same breath and zeroes it, so the line did nothing in the path anyone would trace; it survived only in
      // the case where flush had already come round, and there it was doing work whose justification was somewhere
      // else. With the records zeroed, entering a piece costs a comparison and returns nothing. That is cheap enough
      // that buying it with an argument was the wrong trade.
      memset(ex->sem.dma.va, 0, (size_t)ex->sem.size);
      // TINYNV_CE_ROUTE: the CE channel keeps its own counter across this (it moves once per 16 MiB, so it never comes
      // near 32 bits), and the idle above covered it - so its slot is put back at the value it had reached, or every CE
      // wait after this would sit on a zero nothing will rewrite. What the CE channel had acquired on the graphics
      // slots is in the old numbering and is forgotten.
      if (ex->ce_route) {
        memcpy((uint8_t *)ex->sem.dma.va + SEM_CE, &ex->ce_reserved, sizeof(ex->ce_reserved));
        ex->ce_acq_q[0] = ex->ce_acq_q[1] = 0;
      }
      ex->ce_epoch++;   // and every stream's graphics values are in the old numbering: dep() forgets them
      ex->leg.q[0] = ex->leg.q[1] = 0;
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }

    // Ask again rather than assuming. Flush allocates its own command buffer, from this very region when this is the
    // command-buffer region, and so may have come round already; rewinding on top of a buffer the engine has just been
    // handed would give its bytes away while it reads them.
    off = tinynv_arena_place(rg, bytes, align, &wrap);
    if (wrap) {
      // Refuse rather than carry on. Coming round with a span outstanding means bytes are about to be handed out that
      // something still owns, and that is the one failure here the card would not report - it would launch whatever is
      // in the descriptor now and return a wrong answer thousands of launches later.
      if (tinynv_arena_rewind(rg)) {
        tinynv_fail("the %s region came round with work neither submitted nor pushed",
                    r == AR_DESC ? "descriptor" : "command buffer");
        return NULL;
      }
      off = tinynv_arena_place(rg, bytes, align, &wrap);
      ex->wraps[r]++;
    }
  }
  if (wrap) {
    tinynv_fail("scratch: %llu bytes wanted, the %s region holds %llu", (unsigned long long)bytes,
                r == AR_DESC ? "descriptor" : "command buffer", (unsigned long long)rg->size);
    return NULL;
  }
  // And the same question for a boundary crossed without coming round at all: the piece being entered was last used a
  // lap ago, and its work has to have finished before its bytes are handed out again. This is where the cost of
  // recycling actually lands, and on a region sized for the work it is almost never taken - the piece being reused is
  // several pieces old by the time it comes up.
  //
  // No flush first, deliberately. A piece's value is recorded when its batch is submitted, never before, so what this
  // waits for is already on its way and nothing here has to push it. Flushing would submit the chain being built early
  // - a chain handover costs about fifteen microseconds - to no purpose, and from the command-buffer region it would
  // allocate out from under this very call.
  uint64_t want = tinynv_arena_enter(rg, off, bytes);
  if (want && !exi_sem_reached(ex, want)) {
    double t0 = exi_now();
    if (tinynv_exec_wait(ex, want, 30.0)) return NULL;
    ex->wrap_wait_ns += (uint64_t)((exi_now() - t0) * 1e9);
    ex->seg_waits++;
  }
  *va = rg->mem.va + off;
  tinynv_arena_take(rg, off, bytes);
  // The shadow when the arena is in video memory, the mapping itself when it is in host memory. Either way the caller
  // writes here and the bytes reach the engine when the batch goes.
  return rg->shadow ? rg->shadow + off : (uint8_t *)rg->mem.dma.va + off;
}

static uint32_t *cmd_space(tinynv_exec_t *ex, uint32_t dwords, uint64_t *va) {
  return exi_arena(ex, AR_CMD, (uint64_t)dwords * 4, 4, va);
}

// Begin a batch on a queue.
//
// If the last work went somewhere else, the engine is told to wait for it first. The two queues are independent - a copy
// submitted after a kernel will otherwise start before the kernel has written what it is copying - and while everything
// was waited on by the host that could not happen. It can now, so the ordering has to be in the command stream, which
// is where the oracle puts it too.
int exi_batch_begin(tinynv_exec_t *ex, tinynv_queue_t *q, uint32_t dwords, tinynv_cmdbuf_t *c, uint64_t *va) {
  // Everything that is not a launch is ordered after the launches already built: a copy that reads what a kernel wrote,
  // a wait, the setup batches. flush() clears the count before it builds anything, so the call it makes back into here
  // finds nothing pending and this does not recurse.
  if (tinynv_exec_flush(ex)) return -1;
  // A copy batch cannot carry compute-class methods, and a download that read memory whose bytes were still sitting in
  // our buffer would read stale device memory. So they go out first, in a batch of their own - the old behaviour, and
  // it happens only when a copy follows an upload with no launch between them. One level of recursion at most: the
  // list is empty when that call returns.
  // ...but not during a chain flush. The only copy that runs there is the descriptor delivery, which reads our own
  // mirror and never a caller's memory, so there is nothing for held bytes to be ordered against - and pushing them
  // out here as a compute batch is what broke the timeline. They ride out with the chain batch instead, which is
  // where they belonged all along.
  if (q == &ex->g->gsp.copy_q && ex->inline_pend_n && !ex->in_chain_flush) {
    uint64_t iva;
    tinynv_cmdbuf_t ic;
    if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &ic, &iva)) return -1;
    ex->submitting_inline = 1;
    int rc = exi_run(ex, &ex->g->gsp.compute_q, &ic, iva);
    ex->submitting_inline = 0;
    if (rc) return -1;
  }
  // D-H5: from here this batch commits state (the chain's and the held uploads' CE need, the acquires it claims, the
  // arena space) that only its submit makes true. It is counted open once it holds its command space (below), and stays
  // open until submit_batch takes it; one abandoned on a failure after that, here or in the caller, poisons the exec at
  // the next entry (exi_refuse). A failure to get the space poisons here, by name.
  // The refill's head timestamp, and it has to be built here rather than in run(): run() is handed a command buffer
  // that already holds the batch's launches, so anything it appends times the end. One semaphore method is six dwords
  // and the space for it is reserved here, by the only code that knows the batch has not been sized for it.
  int head_ts = ex->profile && ex->refill_pending && q != &ex->g->gsp.copy_q;
  // Room for any small uploads waiting to ride along. They are compute-class methods, so only a compute batch can
  // carry them; a copy batch has already pushed them out above.
  uint32_t inl = 0;
  if (q != &ex->g->gsp.copy_q)
    for (unsigned i = 0; i < ex->inline_pend_n; i++) inl += TINYNV_INLINE_DWORDS(ex->inline_pend[i].len);
  // Six dwords for the same-queue acquire below (one semaphore method), which every asynchronous compute batch takes.
  uint32_t sq = q != &ex->g->gsp.copy_q && !ex->sync && ex->q_last[0] ? 6u : 0u;
  // TINYNV_CE_ROUTE: and six for an acquire on the dedicated copy channel's slot, when this batch must follow copies
  // there it has not yet been ordered after. Every batch on either graphics queue is (a copy-queue download may read
  // what a routed copy wrote) except the descriptor delivery inside a chain flush, which reads the driver's own mirror
  // and writes the descriptor region and has nothing to do with a caller's copies.
  //
  // How much: stage A (ce_conservative), everything routed so far. Stage B, what this batch's work needs: a chain's
  // batch, the most any launch in it needed when it was added (chain_need_ce); any other batch, the caller's
  // (caller_need_ce); and a compute batch also carries the held inline uploads, so it takes their need too.
  uint64_t ce_need = 0;
  if (ex->ce_route && !(ex->in_chain_flush && q == &ex->g->gsp.copy_q)) {
    int compute = q != &ex->g->gsp.copy_q;
    if (ex->ce_conservative) ce_need = ex->ce_reserved;
    else ce_need = ex->in_chain_flush ? ex->chain_need_ce : exi_caller_need_ce(ex);
    if (compute && ex->inline_need_ce > ce_need) ce_need = ex->inline_need_ce;
    if (compute && ex->in_chain_flush) ex->chain_need_ce = 0;   // the chain goes out in this batch
    if (ce_need > ex->ce_reserved) ce_need = ex->ce_reserved;   // never a value no CE batch was given
    if (ce_need <= ex->ce_acq[q == &ex->g->gsp.copy_q]) ce_need = 0;
  }
  uint32_t cq = ce_need ? 6u : 0u;
  // Not counted open until the space is held, and that order is the fix for the first model's card run (2026-11-20,
  // logs/card-fault-20261120-150014-model client.err:1863). Taking the space can come round the command region, and
  // coming round flushes (tinynv_exec_flush) or waits for the piece's last lap (tinynv_exec_wait): the driver's own
  // work, done for this batch. Both are entries that ask exi_refuse first, and with this batch already counted they read
  // it as abandoned and poisoned a healthy exec, quoting whatever error was last recorded - there, the boot's tolerated
  // RM_USER_SHARED_DATA refusal (sensors_init), which made it look like a mid-decode RM_ALLOC. macuda (exec.c arena()
  // flush and wait) has no such count, which is why it laps the same model's command region and decodes on.
  uint32_t *w = cmd_space(ex, dwords + inl + sq + cq + (head_ts ? 12u : 0u), va);
  if (!w) {
    char why[200];
    snprintf(why, sizeof why, "%s", tinynv_last_error());
    exi_poison(ex, "a batch could not get its command space (%s)", why);
    return -1;   // literally: exi_poison is in another file, and the analyzer cannot see that it never returns 0
  }
  ex->batch_open++;
  *c = (tinynv_cmdbuf_t){.words = w, .n = 0, .cap = dwords + inl + sq + cq + (head_ts ? 12u : 0u)};
  // Synchronously there is nothing to order against: the previous batch was waited on before this one was built, so
  // the acquire would always be already satisfied. Leaving it out is what makes TINYNV_SYNC=1 the pre-d29cb32 path
  // rather than the new path with a wait bolted on, which matters when the question is whether the acquire is the bug.
  //
  // The flush above is load-bearing for this line, and the order of the two is the whole of it. A semaphore acquire
  // breaks the descriptor chain - the oracle says so and works around it by hand, waiting for the previous launch
  // whenever it emits a cross-queue wait on the compute queue. Here the flush has already handed the chain over and
  // moved the timeline to its last value, so waiting for the timeline *is* waiting for the previous launch, and the
  // workaround is the ordering of these two statements rather than a special case. Reverse them and dependent kernels
  // start running underneath a copy that was meant to follow them.
  // Before the acquire, deliberately, and it is the whole point of this one. The stamp below sits AFTER the acquire,
  // so it reports when the batch was allowed to PROCEED - which on the launch path means when the descriptor copy this
  // batch waits on had finished. The pair brackets that wait: this clock is when the engine reached the batch, that
  // one is when it could start, and the difference is time spent waiting on the copy engine rather than on anything
  // the compute engine was doing.
  //
  // Needed because the idle sweep came back flat: a launch after 2 ms of idle costs ~57 us end to end, not 800, so the
  // ~800 us a token boundary spends "starting work already on its ring" is not the engine waking up. A suggested the
  // acquire, and the acquire is the first thing this batch executes.
  if (head_ts && tinynv_cmd_timestamp(c, ex->sem.va + SEM_TS_PRE, ex->reserved + 1)) return -1;
  ex->pending_acquire = ex->pending_acquire_other = 0;
  int qi = q == &ex->g->gsp.copy_q;
  if (!ex->sync && ex->last_q && ex->last_q != q) {
    // Wait on the queue we are switching away from, in its own slot, for the value it was last asked for. Waiting on a
    // shared location for "the last value anyone asked for" was the bug: that number may have been written and then
    // overwritten by the other engine finishing something older, and the acquire then waits for it forever.
    int other = !qi;
    if (ex->q_last[other]) {
      if (tinynv_cmd_wait(c, ex->sem.va + SEM_SLOT(other), ex->q_last[other])) return -1;
      ex->pending_acquire_other = ex->q_last[other];
    }
  }
  // THE SAME-QUEUE ACQUIRE, BEFORE ANY HELD BYTES (H4's address-0 fault, 2026-09-21). Every asynchronous compute batch
  // waits here for the compute work before it. This used to be emitted by tinynv_exec_flush AFTER this function returned
  // - so the held uploads below, which this batch's command stream writes the moment it runs, landed while the previous
  // chain's kernels could still be executing: bytes the guest issued AFTER those launches, underneath them. The standalone
  // batches that carry held bytes on their own (a copy's, a full list's) had no same-queue acquire at all. Now all of
  // them take it, and the chain flush no longer emits a second one.
  if (sq) {
    if (tinynv_cmd_wait(c, ex->sem.va + SEM_SLOT(0), ex->q_last[0])) return -1;
    ex->pending_acquire = ex->q_last[0];
  }
  // The CE channel's value is always one already submitted (a CE batch is handed over the moment it is built), so this
  // can never wait on a release nothing will make. One queue having acquired it orders everything after on that queue.
  if (ce_need) {
    if (tinynv_cmd_wait(c, ex->sem.va + SEM_CE, ce_need)) return -1;
    ex->ce_acq[qi] = ce_need;
  }
  // Emitted here: after both acquires that order this batch, before anything the caller appends, and before the memory
  // barrier a launch batch emits next - so the bytes are written and flushed before any kernel in this batch can read
  // them, and only after every launch the guest issued before them has finished.
  if (q != &ex->g->gsp.copy_q && ex->inline_pend_n) {
    for (unsigned i = 0; i < ex->inline_pend_n; i++)
      if (tinynv_cmd_inline_upload(c, ex->inline_pend[i].dst, ex->inline_pend_buf + ex->inline_pend[i].off,
                                   ex->inline_pend[i].len))
        return -1;
    ex->inline_batches_saved += ex->inline_pend_n;
    ex->inline_pend_n = 0;
    ex->inline_pend_bytes = 0;
    ex->inline_need_ce = 0;   // their CE need was taken by this batch's acquire
  }
  if (q != &ex->g->gsp.copy_q) ex->after_stall = 0;
  ex->last_q = q;
  // After the acquire, deliberately. Before it, this would record the moment the engine reached a wait it may then sit
  // on for as long as the other queue takes - which is not when this batch started working, and would report an idle
  // gap shorter than the truth by exactly the part that is somebody else's fault.
  if (head_ts) {
    if (tinynv_cmd_timestamp(c, ex->sem.va + SEM_TS_START, ex->reserved + 1)) return -1;
    ex->refill_pending = 0;
    ex->refill_armed = 1;
    ex->refill_armed_n++;
    if (ex->refill_host_t0 > 0.0) {
      ex->refill_host_ns += (uint64_t)((exi_now() - ex->refill_host_t0) * 1e9);
      ex->refill_build_ns += ex->prof_ns[PROF_LAUNCH] - ex->refill_build_t0;
      ex->refill_host_n++;
      ex->refill_host_t0 = 0.0;
    }
    // The head timestamp is written into this batch's command buffer HERE, at its beginning, but the engine does not
    // execute it until the batch is submitted and picked up. So the gpu-measured gap runs from the engine going idle
    // all the way to the engine starting again, and the host-measured gap above stops at the moment the host began
    // BUILDING - the launches, the push and the submit all come after it. That is why the two differ by ~850 us and
    // neither half is wrong: they are measuring different ends of the same interval.
    //
    // This closes it. The clock is taken again when the batch is actually handed over, so the interval splits into
    // three: the caller turning the token around, this driver building and submitting, and whatever the engine takes
    // to start work that is already on the ring. The last of those is the only one with nowhere else to hide.
    ex->refill_submit_open = 1;
  }
  return 0;
}

// Hand a finished batch to a queue and wait for it. The release at the end of every batch is what is waited on.
// The half that is the same however the batch releases: make the bytes visible, hand them over, and move the timeline
// to what the batch will have reached. Synchronously, wait for it here.
int exi_submit_batch(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va, uint64_t upto,
                       int links) {
  if (ex->batch_open > 0) ex->batch_open--;   // handed over: from here a failure poisons by name (D-H5)
  uint64_t seq = ex->nsubmit++;
  if (ex->ntrail < TINYNV_EXEC_TRAIL) {
    size_t at = (size_t)ex->ntrail++;
    ex->trail[at].seq = seq;
    ex->trail[at].slot = q->entries ? q->put % q->entries : 0;
    ex->trail[at].head_va = ex->pending_head_va;
    ex->trail[at].head_sum = ex->pending_head_sum;
    ex->trail[at].va = cmdbuf_va;
    ex->trail[at].acquire = ex->pending_acquire;
    ex->trail[at].acquire_other = ex->pending_acquire_other;
    ex->trail[at].upto = upto;
    ex->trail[at].dwords = c->n;
    ex->trail[at].copy = q == &ex->g->gsp.copy_q;
    ex->trail[at].links = (uint8_t)(links > 255 ? 255 : links);
  } else {
    ex->ndropped++;
  }
  ex->pending_head_va = ex->pending_head_sum = 0;
  ex->pending_acquire = ex->pending_acquire_other = 0;

  // The one crossing. Everything this batch needs the engine to read - descriptors, constant buffers, the command
  // buffer itself - was built in the shadow and goes over in a single block write, so the engine then reads all of it
  // out of video memory locally. That is the whole change: it replaces roughly twenty small non-posted fetches coming
  // back across the link per launch with one posted write going out per batch.
  // Nothing is read back after this. These bytes and the ring's write pointer go to the same place by the same path,
  // and tinynv_submit reads that pointer back before it rings, which cannot pass these writes either.
  for (int r = 0; r < 2; r++) tinynv_arena_submitted(&ex->region[r], upto);
  { PROF_START(ex); int pushed = push_shadow(ex); PROF_END(ex, PROF_PUSH);
    if (pushed) { char why[200]; snprintf(why, sizeof why, "%s", tinynv_last_error());
                  return exi_poison(ex, "a batch's command bytes did not reach video memory (%s)", why); } }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  { PROF_START(ex);
    // Deferred, this writes the ring entry and the pointer and stops. The next batch out calls tinynv_submit, whose
    // ring half announces everything staged - so the pair costs one round trip instead of two. Never deferred
    // synchronously: submit_batch waits at the end of this function, and waiting on a batch nobody has rung is a hang.
    // Staged (the ring entry and the write pointer, posted writes) and announced (one read as the fence, then the
    // doorbells) are timed apart: the read is a round trip to the server process and the writes are not.
    int rc = tinynv_submit_stage(ex->g, q, cmdbuf_va, c->n);
    PROF_END(ex, PROF_SUBMIT);
    if (rc) { char why[200]; snprintf(why, sizeof why, "%s", tinynv_last_error());
              return exi_poison(ex, "a batch could not be staged (%s)", why); }
    if (!(ex->defer_ring && !ex->sync)) {
      PROF_START(ex);
      rc = ex->ring_async ? tinynv_submit_ring_send(ex->g) : tinynv_submit_ring(ex->g);
      PROF_END(ex, PROF_RING);
      if (rc) { char why[200]; snprintf(why, sizeof why, "%s", tinynv_last_error());
                return exi_poison(ex, "a staged batch could not be announced (%s)", why); }
    } }
  ex->nsubmit_kind[q == &ex->g->gsp.copy_q ? 2 : links ? 0 : 1]++;
  ex->hist[ex->nhist % 128].dwords = c->n; ex->hist[ex->nhist % 128].copy = q == &ex->g->gsp.copy_q;
  ex->hist[ex->nhist % 128].links = (uint8_t)(links > 255 ? 255 : links); ex->nhist++;
  // The highest value handed over, not the most recent one. With the descriptor delivery submitting a copy that takes
  // a number after the chain's, the compute batch is submitted with a LOWER value than the copy that preceded it, and
  // a timeline that took the latest would step backwards - under-waiting at the next idle, which is a wrap handing out
  // bytes an engine is still reading.
  // See the arm in batch_begin: this is the far end of the host's half of a refill.
  if (ex->refill_submit_open && ex->refill_submit_from > 0.0) {
    ex->refill_submit_ns += (uint64_t)((exi_now() - ex->refill_submit_from) * 1e9);
    ex->refill_submit_n++;
    ex->refill_submit_open = 0;
    ex->refill_submit_from = 0.0;
  }
  // Anything that gets here other than an inline upload is work a caller may have to wait for. Set at the point of
  // submission rather than inferred later: a flag that is only correct if every future path remembers to set it is the
  // shape that has cost this project three card runs today, so the default is "needs waiting" and the single
  // exception is stated where it is taken.
  // Loud, because the silent version of this cost a day. A compute submission inside a chain flush takes a LATER
  // timeline value than the chain that is handed over after it, so the slot goes backwards by the length of the
  // chain - and the only symptom is a warning thousands of launches later, or a fault, or nothing at all for 370
  // requests. Anything reaching here in that window is the same bug wearing a different hat.
  if (ex->in_chain_flush && q == &ex->g->gsp.compute_q)
    return tinynv_fail("a compute batch was submitted inside a chain flush: it takes timeline value %llu and the "
                       "chain handed over after it releases a lower one, so the timeline would go backwards by the "
                       "length of the chain", (unsigned long long)upto);
  if (!ex->submitting_inline && !ex->internal_work) ex->needs_wait = 1;   // the driver's own work is waited for by the driver
  // TINYNV_CE_ROUTE stage B: this batch is the caller's work, so a later routed copy on its stream is ordered after it.
  // Not a chain's batch or its descriptor delivery (each launch was noted when it joined the chain, against ITS stream
  // - the flush may be running on another's behalf), and not a batch that only carries held uploads (noted when held).
  if (ex->ce_route && !ex->in_chain_flush && !ex->chain_submit && !ex->submitting_inline)
    exi_note_q(exi_caller(ex), q == &ex->g->gsp.copy_q, upto);
  if (upto > ex->timeline) ex->timeline = upto;
  ex->q_last[q == &ex->g->gsp.copy_q] = upto;
  return ex->sync ? tinynv_exec_wait(ex, upto, 30.0) : 0;
}

// Diagnostic only, built for the 2026-09-18 MoE per-token descriptor-delta measurement. Dumps every submitted
// batch's raw dwords, exactly as built, so two decode tokens' worth of batches can be diffed offline. TINYNV_
// DUMP_CMD=<path> turns it on; unset, this is one getenv call, cached.
//
// NEEDS A REAL DEVICE - checked and it does not work on the null device, corrected here after finding out the
// hard way: tinynv.c's launch path only reaches tinynv_exec_run (and so this hook) when s->dev->has_pci; without
// a card it takes an early-return "would launch" print and never touches exec.c's batch machinery at all. There
// is no card-free way to capture this.
//
// MEASURED, real hardware, 16-token MoE decode (Qwen3.5-35B-A3B), two consecutive steady-state tokens (same
// 26-record size sequence, so aligned position-for-position): of 2,435 dwords submitted per token across those
// 26 batches, only 65 (2.7%, 260 bytes) actually differ from the previous token - one dword in the big compute
// chain, three per small copy-engine record (mostly KV-cache write offset/address pairs). The changed values are
// not just small, they are PREDICTABLE FIXED-STRIDE COUNTERS: the offset field advances by exactly the same
// delta every layer within a token (e.g. +2635), and the paired address dwords advance by exactly the same
// delta every layer too (+4276224 bytes) - consistent with the ggml-cuda code-level finding that MoE expert
// selection is expressed as small on-device buffer *content* (mmid.cu's ids/ids_src1), never as changed launch
// addresses. This is well inside TINYNV_INLINE_MAX (a single call) and the default inline-pend budget with
// large margin - confirms extending the existing, already-hardware-proven TINYNV_INLINE_UPLOAD path to patch
// this delta in place is sufficient; no second GPFIFO channel is needed for this specific problem.
// Record format: [u32 queue: 0=compute 1=copy][u32 n dwords][n*4 bytes], appended, never truncated.
static void dump_cmd_maybe(const tinynv_queue_t *q, const tinynv_exec_t *ex, const tinynv_cmdbuf_t *c) {
  static int checked = 0;
  static FILE *f = NULL;
  if (!checked) {
    checked = 1;
    const char *path = getenv("TINYNV_DUMP_CMD");
    if (path && *path) f = fopen(path, "ab");
  }
  if (!f) return;
  uint32_t hdr[2] = {(uint32_t)(q == &ex->g->gsp.copy_q), c->n};
  fwrite(hdr, sizeof(hdr), 1, f);
  fwrite(c->words, 4, c->n, f);
  fflush(f);
}

int exi_run(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va) {
  dump_cmd_maybe(q, ex, c);
  // The timeline only moves once the work is actually on the ring. Advancing first and then failing to submit would
  // leave a value nothing will ever release, and every wait after it - including the arena's - would sit out its whole
  // timeout before reporting a fault that happened somewhere else entirely.
  uint64_t at = ex->reserved + 1;
  // The copy engine releases the timeline itself; the compute engine is released by the host methods. See
  // tinynv_cmd_copy_release: a host-method release on a copy channel can retire before the engine has drained, which
  // asynchronously means a kernel starts reading a buffer the copy is still writing. The copy engine's own release is
  // one word, so the timeline has to stay inside 32 bits for the two to agree on the same eight bytes. That is 4
  // billion batches, which nothing will reach, and refusing is still better than wrapping where nobody is looking.
  if (at > 0xffffffffull) return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at);
  int is_copy = q == &ex->g->gsp.copy_q;
  uint64_t slot = ex->sem.va + SEM_SLOT(is_copy);
  // The head timestamp used to be emitted here and was wrong twice over: appended after the caller's launches, and
  // carrying RELEASE_WFI, so it recorded when the batch FINISHED. batch_begin emits it now, at the head, without the
  // wait. See tinynv_cmd_timestamp.
  // Under the profile the compute release carries a clock, for the same reason the chain tail's does: everything that
  // advances this timeline has to leave a timestamp beside it, or a batch that ends here rather than in a chain leaves
  // the previous chain's clock sitting at +8 and the next refill measures against it. Free - this release already
  // waits for idle, and a four word report costs eight bytes of a 128 byte stride.
  if (ex->profile && is_copy && tinynv_cmd_copy_timestamp(c, ex->sem.va + SEM_TS_COPY, at)) return -1;
  if (is_copy ? tinynv_cmd_copy_release(c, slot, at)
              : (ex->profile ? tinynv_cmd_release_clocked(c, slot, at) : tinynv_cmd_release(c, slot, at)))
    return -1;
  ex->reserved = at;
  return exi_submit_batch(ex, q, c, cmdbuf_va, at, 0);
}
