// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: copies: copy, upload, download, zero, the stage buffers, and the CE_ROUTE channel.
#include "exec_internal.h"


static int poison_copy_command(tinynv_exec_t *ex) {
  char reason[200];
  snprintf(reason, sizeof reason, "%s", tinynv_last_error());
  return exi_poison(ex, "the copy batch could not be built (%s)", reason);
}

int tinynv_exec_copy(tinynv_exec_t *ex, uint64_t dst_va, uint64_t src_va, uint64_t bytes) {
  if (exi_refuse(ex)) return -1;   // D-H5
  if (!bytes) return 0;
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.copy_q, ex->profile ? 78 : 72, &c, &va)) return -1;
  // Before the transfer methods and after batch_begin's acquire, so it marks the moment this batch's own work starts.
  // A's question, and it is the one split nothing so far can make: the decode's logits copy takes ~600 us from the end
  // of compute to its completion stamp, against <=245 us for the same 993 KB transfer issued cold in d2h_bench. If
  // start-tail is most of the difference the copy engine is late to begin; if end-start is, the transfer itself runs
  // slower here than on the bench, which would point at where the staging buffer lives rather than at scheduling.
  if (ex->profile && tinynv_cmd_copy_timestamp(&c, ex->sem.va + SEM_TS_CSTART, ex->reserved + 1)) return poison_copy_command(ex);
  if (tinynv_cmd_copy(&c, dst_va, src_va, bytes)) return poison_copy_command(ex);
  return exi_run(ex, &ex->g->gsp.copy_q, &c, va);
}

// TINYNV_CE_ROUTE: one batch on the dedicated copy channel - acquires on the graphics channels' slots for want[0]
// (compute) and want[1] (copy queue), each only past what the channel has already acquired, then the transfer (none
// when bytes is 0) and the copy engine's own release of the next CE value. Handed over and announced at once, so a CE
// value is never one whose batch has not been submitted.
//
// INVARIANT: an acquire only ever names a value whose releasing batch is already on a ring. A value past that hangs the
// channel - and tearing down a hung copy-engine group has never been exercised. So each want is clamped to the last
// value submitted on its queue; a caller that asks for more gets "everything so far", which is conservative, never a hang.
static int ce_submit(tinynv_exec_t *ex, const uint64_t want[2], uint64_t dst, uint64_t src, uint64_t bytes) {
  uint64_t at = ex->ce_reserved + 1;
  if (at > 0xffffffffull) return tinynv_fail("the dedicated copy channel's timeline has run past 32 bits");
  unsigned slot = (unsigned)(at % TINYNV_CE_CMD_SLOTS);
  if (ex->ce_cmd_val[slot] && exi_ce_wait(ex, ex->ce_cmd_val[slot], 30.0)) return -1;   // its last batch is done with it
  // HAZARD H1, the ~2 s acquire timeout every channel is allocated with (NVOS04_FLAGS_CHANNEL_PBDMA_ACQUIRE_TIMEOUT,
  // gsp.c new_queue): "if a host semaphore acquire does not complete in about 2 sec, it will time out and trigger a RC
  // error". A routed copy ordered after compute that is still queued would park this channel on that acquire for as
  // long as the backlog takes - and nothing bounds a backlog. So the HOST waits for those values first, with the
  // ordinary bounded, diagnosed wait, and the acquires below are only ever already satisfied: they stay as the
  // ordering's statement and as a guard. A copy that has to follow compute cannot overlap that compute anyway; what is
  // lost is only that the host blocks here instead of the channel. TINYNV_CE_NO_HOSTWAIT=1 skips this, for the probe
  // that reproduces the hazard (test/ce_hazard.c), and never otherwise.
  if (!ex->ce_no_hostwait) {
    uint64_t need = 0;
    for (int q = 0; q < 2; q++) {
      uint64_t w = want[q] < ex->q_last[q] ? want[q] : ex->q_last[q];
      if (w > ex->ce_acq_q[q] && exi_sem_read_slot(ex, q) < w && w > need) need = w;
    }
    if (need) {
      ex->ce_gfx_waiting = 1;
      int rc = tinynv_exec_wait(ex, need, 30.0);
      ex->ce_gfx_waiting = 0;
      if (rc) return -1;
      ex->ce_gfx_waits++;
    }
  }
  tinynv_cmdbuf_t c = {.words = (uint32_t *)((uint8_t *)ex->ce_cmd.dma.va + (uint64_t)slot * CE_CMD_SLOT_BYTES), .n = 0,
                       .cap = CE_CMD_SLOT_BYTES / 4};
  uint64_t acq[2] = {ex->ce_acq_q[0], ex->ce_acq_q[1]};
  for (int q = 0; q < 2; q++) {
    uint64_t w = want[q] < ex->q_last[q] ? want[q] : ex->q_last[q];
    if (w > acq[q]) {
      if (tinynv_cmd_wait(&c, ex->sem.va + SEM_SLOT(q), w)) return -1;
      acq[q] = w;
    }
  }
  if (bytes && tinynv_cmd_copy(&c, dst, src, bytes)) return -1;
  if (tinynv_cmd_copy_release(&c, ex->sem.va + SEM_CE, at)) return -1;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);   // the batch is in host memory before its ring entry is written
  if (exi_submit(ex, &ex->g->gsp.ce_copy_q, ex->ce_cmd.va + (uint64_t)slot * CE_CMD_SLOT_BYTES, c.n)) return -1;
  ex->ce_reserved = at;
  ex->ce_cmd_val[slot] = at;
  ex->ce_acq_q[0] = acq[0];
  ex->ce_acq_q[1] = acq[1];
  return 0;
}

// Before the first routed chunk of an upload: (1) any held inline uploads go out - they were issued before this copy
// and ride in a compute batch, which nothing would otherwise send before the CE channel writes past them (the first
// test_hw_ce_overlap run read exactly that back); (2) the pending chain is handed over; (3) everything staged is
// announced. (2) and (3) are what let kernels already issued start BEFORE the caller blocks in the staging memcpy.
static int ce_prepare(tinynv_exec_t *ex) {
  if (exi_flush_held(ex)) return -1;   // the chain, and any held bytes (at its head, or in a batch of their own)
  return exi_ring(ex);
}

// Wait until nothing is still reading staging buffer s, so the processor may write into it. With one buffer this was
// implicit - every chunk drained the whole device - and with two it is the only thing keeping a memcpy from landing
// on top of a transfer that is still in flight. Cheap when nothing is pending, which is the common case.
static int stage_claim(tinynv_exec_t *ex, int s) {
  // a routed chunk on the dedicated copy channel may be what is still reading it (TINYNV_CE_ROUTE; 0 otherwise)
  if (ex->stage_pend_ce[s]) {
    if (exi_ce_wait(ex, ex->stage_pend_ce[s], 30.0)) return -1;
    ex->stage_pend_ce[s] = 0;
  }
  if (!ex->stage_pend[s]) return 0;
  if (tinynv_exec_wait(ex, ex->stage_pend[s], 30.0)) return -1;
  ex->stage_pend[s] = 0;
  return 0;
}
int tinynv_exec_stage_claim(tinynv_exec_t *ex) {
  if (exi_refuse(ex)) return -1;   // D-H5
  ex->claim_ext_n++;
  if (ex->stage_pend[0]) ex->claim_ext_blocked++;
  return stage_claim(ex, 0);
}

int tinynv_exec_upload(tinynv_exec_t *ex, uint64_t dst_va, const void *src, size_t n) {
  if (exi_refuse(ex)) return -1;   // D-H5
  const uint8_t *p = src;
  // Small, whole dwords, aligned: everything else goes to the engine built for moving bytes. The 20480-byte copy of
  // the seven stays there too - past a few KB the pushbuffer itself has to reach the card, so inlining stops paying.
  if (ex->inline_upload && n && n <= ex->inline_max && !(n & 3u) && !(dst_va & 3u)) {
    // AN UPLOAD NEVER LANDS BEFORE A LAUNCH THAT PRECEDES IT (H4's address-0 fault, 2026-09-21). Held bytes ride at the
    // HEAD of the next compute batch, and a chain's launches are accumulated before that batch is begun - so an upload
    // issued between launch k and k+1 of a pending chain landed before launch 1. A kernel earlier in the chain that
    // wrote the destination (a zero-fill, say) then ran AFTER the new bytes and overwrote them, and a later kernel read
    // what it left: a pointer table still zero, a read of address 0. TINYNV_SYNC=1 hid it, because every batch was
    // waited on. The pending chain is handed over first, so the bytes ride behind these launches, at the head of the
    // next batch, after its same-queue acquire on them. It costs a chain boundary per upload issued mid-chain, and
    // nothing when uploads come before a step's launches, which is where llama.cpp and every H-run until H4 put them.
    if (ex->nchain && tinynv_exec_flush(ex)) return -1;
    // BUFFERED, not submitted, and that is the whole of the fix. This took a batch, a doorbell and an idle of its own
    // - and worse, batch_begin FLUSHES the pending chain, so every tiny copy forced whatever launches were queued out
    // early. Six a token. Session A measured the round trip at ~50 us a copy and then showed, by removing the wait
    // after it and seeing nothing move, that the cost is getting the batch onto the ring rather than waiting for it.
    //
    // The bytes are copied out of the caller's buffer here, so the caller may reuse it the moment this returns - which
    // is the only guarantee a synchronous upload owes. Nothing has to reach the card until something else goes, and
    // batch_begin emits these into the next compute batch before anything in it can observe them.
    if (ex->inline_pend_n == ex->inline_pend_max || ex->inline_pend_bytes + n > ex->inline_pend_bytes_max) {
      // Full. Prefer to let the held bytes ride out with work that is ALREADY pending rather than building a batch
      // for them - which is the whole point of holding them, and the version of this branch that went to the card
      // first got it wrong: it called batch_begin, whose flush hands the pending chain over, and the chain's own
      // batch_begin drained the held list into THAT batch. The list was then empty and the batch built here carried
      // nothing but an acquire and a release. A wasted submit, on the path whose entire purpose is to remove submits,
      // and it only shows up when a chain is pending - which at one slot it never is and under batching it always is.
      if (tinynv_exec_flush(ex)) return -1;
      if (ex->inline_pend_n) {
        // Nothing was pending to carry them, so they do need a batch. This is the original case: a caller uploading
        // far more than a step's worth without ever launching anything.
        uint64_t va;
        tinynv_cmdbuf_t c;
        if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va)) return -1;
        ex->submitting_inline = 1;
        int rc = exi_run(ex, &ex->g->gsp.compute_q, &c, va);
        ex->submitting_inline = 0;
        if (rc) return -1;
        ex->inline_forced_n++;
      } else {
        ex->inline_rode_flush_n++;
      }
    }
    // TINYNV_CE_ROUTE stage B: the bytes ride the first compute batch reserved after this point, so the stream's next
    // routed copy waits for compute >= reserved + 1 (nothing is pending - a mid-chain upload flushed above); and that
    // batch must acquire whatever routed copies this stream is ordered after, which may have written the same bytes.
    if (ex->ce_route) {
      exi_note_q(exi_caller(ex), 0, ex->reserved + 1);
      uint64_t need = exi_caller_need_ce(ex);
      if (need > ex->inline_need_ce) ex->inline_need_ce = need;
    }
    exi_inline_pend_push(ex, dst_va, src, (uint32_t)n);
    ex->inline_n++;
    ex->inline_bytes += n;
    return 0;   // no batch, no doorbell, no wait; and needs_wait is deliberately untouched
  }
  ex->upload_ce_n++;
  ex->needs_wait = 1;
  // Checked at init, so reaching here NULL means the exec state was overwritten after it - which is worth saying in
  // those words, because the segfault it replaces points at this memcpy and hides the fact that the pointer is the
  // victim rather than the culprit. Eight probe runs died here and the backtrace never said which.
  if (!ex->stage[0].dma.va)
    return tinynv_fail("the copy staging buffer's host mapping is NULL at upload time on exec %p (gpu va %#llx) - "
                       "compare the exec pointer with the one that reported the buffer ready at startup: the same "
                       "pointer means the state was overwritten, a different one means this device was never set up",
                       (void *)ex, (unsigned long long)ex->stage[0].va);
  ex->up_calls++;
  { unsigned b = 0; for (size_t t = n; t >= (1u << 16) && b < 7; t >>= 2) b++; ex->up_hist[b]++; }
  // TINYNV_CE_ROUTE: the chunks go to the dedicated copy channel. Not while a token is being recorded - its copies are
  // ordered against the recording by the replay's batch, which knows only the two graphics queues.
  int route = ex->ce_route && !ex->rec;
  if (route && ce_prepare(ex)) return -1;
  unsigned chunk_i = 0;
  for (size_t off = 0; off < n; off += STAGE_BYTES, chunk_i++) {
    size_t chunk = n - off < STAGE_BYTES ? n - off : STAGE_BYTES;
    int sb = chunk_i & 1;
    // Asked BEFORE the clock starts, so the read does not land in the memcpy figure. This is the measurement the
    // whole second-copy-channel question turns on: a copy can only be overlapped with compute that is actually in
    // flight, and the loop below then idles the entire device anyway. If this is always "idle", there is nothing to
    // overlap and a channel on its own runlist cannot help.
    // Weight loading is counted apart. Before the first kernel is ever submitted the compute engine is idle by
    // definition, and a 7.6 GB model load is some 475 chunks - enough to drown the few hundred that matter.
    if (!ex->q_last[0]) ex->up_load_chunks++;
    else if (ex->q_last[0] > exi_sem_read_slot(ex, 0)) ex->up_busy_n++;
    else ex->up_idle_n++;
    ex->up_chunks++;
    // Wait only for the copy that last read THIS buffer - two chunks back - instead of draining the device. That
    // one-line difference is the whole point: the previous chunk's transfer stays in flight across this memcpy.
    double t2 = exi_now();
    if (ex->stage_single) sb = 0;   // TINYNV_STAGE_SINGLE=1: the old one-buffer, drain-every-chunk behaviour, kept
    ex->claim_up_n++;
    if (ex->stage_pend[sb]) ex->claim_up_blocked++;
    if (stage_claim(ex, sb)) return -1;
    double t0 = exi_now();
    memcpy(ex->stage[sb].dma.va, p + off, chunk);
    double t1 = exi_now();
    if (route) {
      // Stage A (TINYNV_CE_CONSERVATIVE, or the legacy stream): after everything submitted on both graphics queues.
      // Stage B: after this stream's own graphics work and the legacy stream's. The staging buffer needs nothing on
      // the GPU: stage_claim above waited, on the CPU, for whatever last read it.
      uint64_t want[2];
      exi_caller_want_q(ex, want);
      if (ce_submit(ex, want, dst_va + off, ex->stage[sb].va, chunk)) return -1;
      exi_caller(ex)->ce = ex->ce_reserved;
      ex->stage_pend_ce[sb] = ex->ce_reserved;
      ex->ce_n++;
      ex->ce_bytes += chunk;
    } else {
    if (tinynv_exec_copy(ex, dst_va + off, ex->stage[sb].va, chunk)) return -1;
    // What this copy will have reached when it is done reading the buffer. q_last[1] is the copy queue's slot, set
    // by the run() that tinynv_exec_copy just performed.
    ex->stage_pend[sb] = ex->q_last[1];
    }
    // the arm this replaced: nothing may be in flight when the chunk ends, so the next memcpy is unconditionally safe
    if (ex->stage_single) { if (tinynv_exec_idle(ex)) return -1; ex->stage_pend[sb] = 0; }
    ex->up_memcpy_s += t1 - t0; ex->up_submit_s += exi_now() - t1; ex->up_wait_s += t0 - t2;
  }
  return 0;
}

// The staging buffer, for the one caller that has to drive the device->stage step itself: a download served by a
// caller's kernel rather than by the copy engine. Kernels live in tinynv.c and the stage lives here; this is the
// smaller thing to expose.
// Bracket the driver's own work, so the profile does not mistake it for the caller's. See the tail stamp in
// tinynv_exec_flush.
void tinynv_exec_set_internal(tinynv_exec_t *ex, int on) { ex->internal_work = on; }

uint64_t tinynv_exec_stage_va(const tinynv_exec_t *ex) { return ex->stage[0].va; }
void *tinynv_exec_stage_host(const tinynv_exec_t *ex) { return ex->stage[0].dma.va; }
size_t tinynv_exec_stage_bytes(void) { return STAGE_BYTES; }

int tinynv_exec_download(tinynv_exec_t *ex, void *dst, uint64_t src_va, size_t n) {
  if (exi_refuse(ex)) return -1;   // D-H5
  uint8_t *p = dst;
  for (size_t off = 0; off < n; off += STAGE_BYTES) {
    size_t chunk = n - off < STAGE_BYTES ? n - off : STAGE_BYTES;
    // Let the compute drain before the copy is issued, so the copy's acquire is already satisfied when the channel is
    // first looked at and it is never switched out waiting. See tinynv_exec_download_sync_first.
    if (ex->download_sync_first && tinynv_exec_idle(ex)) return -1;
    // TINYNV_CE_ROUTE: the copy below writes staging buffer 0, and a routed chunk on the other channel may still be
    // reading it - nothing on the copy queue is ordered against that channel by its own position any more.
    if (ex->stage_pend_ce[0]) {
      if (exi_ce_wait(ex, ex->stage_pend_ce[0], 30.0)) return -1;
      ex->stage_pend_ce[0] = 0;
    }
    if (tinynv_exec_copy(ex, ex->stage[0].va, src_va + off, chunk)) return -1;
    if (tinynv_exec_idle(ex)) return -1;   // reading a result is one of the few places that has to wait
    ex->stage_pend[0] = 0;                 // the idle above covers anything that was reading it
    // Recorded before the write, not after, so a fault inside this very memcpy still leaves the span behind.
    tinynv_note_host_write(p + off, chunk, "download: stage -> caller");
    memcpy(p + off, ex->stage[0].dma.va, chunk);
  }
  return 0;
}

// Zero a range of device memory, through the copy engine because that is the only thing that can reach it.
//
// `tinynv_mm_alloc_buffer`'s zero flag cannot do this: it writes through the window onto video memory and skips, in
// silence, anything past the end of it. On a card behind thunderbolt the window is 256 MB of 32 GB, so for almost every
// allocation that flag is a no-op that looks like a guarantee.
int tinynv_exec_zero(tinynv_exec_t *ex, uint64_t va, uint64_t bytes) {
  if (exi_refuse(ex)) return -1;   // D-H5
  if (!bytes) return 0;
  uint64_t chunk = ex->stage[0].size < bytes ? ex->stage[0].size : bytes;
  if (stage_claim(ex, 0)) return -1;   // an upload's copy may still be reading this buffer
  memset(ex->stage[0].dma.va, 0, (size_t)chunk);
  for (uint64_t off = 0; off < bytes; off += chunk) {
    uint64_t n = bytes - off < chunk ? bytes - off : chunk;
    if (tinynv_exec_copy(ex, va + off, ex->stage[0].va, n)) return -1;
  }
  return tinynv_exec_idle(ex);   // the pattern lives in the staging buffer; nobody may refill it until this is done
}

// TINYNV_CE_ROUTE=1: bring up routing to the dedicated copy channel, or say in one line why not and leave every copy
// where it was. Never half-enabled: ce_route is set last, after the channel has bound its class and carried a checked
// copy in the exact shape a routed chunk has. Returns -1 only for what would also fail without routing.
int tinynv_exec_ce_route_init(tinynv_exec_t *ex) {
  const char *e = getenv("TINYNV_CE_ROUTE");
  if (!(e && *e && *e != '0')) return 0;
  tinynv_gsp_t *gsp = &ex->g->gsp;
  { const char *k = getenv("TINYNV_CE_CONSERVATIVE"); ex->ce_conservative = k && *k && *k != '0'; }
  { const char *k = getenv("TINYNV_CE_NO_HOSTWAIT"); ex->ce_no_hostwait = k && *k && *k != '0'; }
  if (ex->ce_no_hostwait)
    fprintf(stderr, "libtinynv: TINYNV_CE_NO_HOSTWAIT=1: a routed copy that must follow queued compute ACQUIRES it on the "
                    "copy channel instead of the host waiting first - over ~2 s of backlog that is an RC error. For the "
                    "hazard probe only.\n");
  const char *why = NULL;
  // Only the configuration test_hw_ce_overlap measured: asynchronous, doorbells rung in line, no lent kernel.
  if (ex->sync) why = "TINYNV_SYNC waits on every batch, so nothing could overlap anyway";
  else if (ex->ring_async) why = "TINYNV_RING_ASYNC defers doorbells, and a CE acquire must only name announced work";
  else if (ex->keepalive) why = "TINYNV_KEEPALIVE parks a kernel that a CE acquire on the compute slot would wait out";
  else if (ex->no_chain_deps) why = "TINYNV_NO_CHAIN_DEPS leaves no timeline value that means a kernel finished";
  else if (!gsp->ce_ready || !gsp->ce_copy_q.entries)
    why = "the copy-engine group did not come up whole (see the 'CE group' / 'CE channel' lines above)";
  if (!why && tinynv_mm_alloc_buffer(&ex->g->mm, CE_CMD_BYTES, 1, 1, 1, 0, 0, &ex->ce_cmd)) why = tinynv_last_error();
  if (!why && !ex->ce_cmd.dma.va) why = "its command buffers came back with no host mapping";
  if (why) {
    fprintf(stderr, "libtinynv: TINYNV_CE_ROUTE was asked for and is NOT in effect: %s. Every copy stays on the graphics "
                    "copy queue.\n", why);
    return 0;
  }
  memset(ex->ce_cmd.dma.va, 0, (size_t)ex->ce_cmd.size);
  uint8_t *host = ex->ce_cmd.dma.va;
  // 1. bind the copy class on subchannel 4 - the class new_queue allocated on this channel (TINYNV_CE_CLASS, when set,
  //    overrides it there and so here) - and release CE value 1, exactly as the probe's P0 did.
  uint32_t cls = ex->g->dev.class_dma_copy;
  { const char *cs = getenv("TINYNV_CE_CLASS"); if (cs) cls = (uint32_t)strtoul(cs, NULL, 0); }
  tinynv_cmdbuf_t c = {.words = (uint32_t *)host, .n = 0, .cap = CE_CMD_SLOT_BYTES / 4};
  int bad = tinynv_cmd_copy_setup(&c, ex->sem.va + SEM_CE, 0, cls);
  if (!bad) { __atomic_thread_fence(__ATOMIC_SEQ_CST); bad = exi_submit(ex, &gsp->ce_copy_q, ex->ce_cmd.va, c.n); }
  if (!bad) { ex->ce_reserved = 1; ex->ce_cmd_val[0] = 1; bad = exi_ce_wait(ex, 1, 2.0); }
  // 2. one 4 KB host-to-host copy in the production shape: acquires on both graphics slots (satisfied - the setup batches
  //    were waited for), the transfer, the copy engine's own release. Its bytes are compared, so a release that landed
  //    without a transfer cannot pass.
  int mismatch = 0;
  if (!bad) {
    uint32_t *src = (uint32_t *)(host + CE_CHECK_OFF), *dst = (uint32_t *)(host + CE_CHECK_OFF + CE_CHECK_BYTES);
    for (uint32_t i = 0; i < CE_CHECK_BYTES / 4; i++) src[i] = 0x9E3779B1u * (i + 1);
    bad = ce_submit(ex, ex->q_last, ex->ce_cmd.va + CE_CHECK_OFF + CE_CHECK_BYTES, ex->ce_cmd.va + CE_CHECK_OFF,
                    CE_CHECK_BYTES);
    if (!bad) bad = exi_ce_wait(ex, ex->ce_reserved, 2.0);
    if (!bad) mismatch = memcmp(src, dst, CE_CHECK_BYTES) != 0;
  }
  // A failed health probe during either wait means the device is lost, not an optional routing failure.
  if (bad && tinynv_gpu_lost(ex->g) && !ex->poisoned) {
    char reason[200];
    snprintf(reason, sizeof reason, "%s", tinynv_last_error());
    exi_poison(ex, "the gpu was lost during copy-channel bring-up (%s)", reason);
  }
  // A submission that failed is not a channel to fall back from: the submit path is stopped for the whole gpu (submit.c;
  // the failed batch's entry and pointer may be in the ring) and the exec is poisoned, so the boot fails here.
  if (ex->poisoned) {
    fprintf(stderr, "libtinynv: TINYNV_CE_ROUTE was asked for and its bring-up could not submit to the copy engine %#x "
                    "channel: %s\n", gsp->ce_engine, ex->poison_why);
    return -1;
  }
  if (bad || mismatch) {
    fprintf(stderr, "libtinynv: TINYNV_CE_ROUTE was asked for and is NOT in effect: the copy engine %#x channel %s (%s). "
                    "Every copy stays on the graphics copy queue.%s\n", gsp->ce_engine,
            mismatch ? "carried its 4 KB self-check copy and the bytes are WRONG" : "failed its setup or self-check",
            mismatch ? "compared through the host mapping" : tinynv_last_error(),
            bad ? " If it timed out the channel may be wedged; its teardown with work stuck on it has never been tried, "
                  "so treat this run's exit as suspect." : "");
    ex->ce_reserved = 0;
    memset(ex->ce_cmd_val, 0, sizeof ex->ce_cmd_val);
    ex->ce_acq_q[0] = ex->ce_acq_q[1] = 0;
    return 0;
  }
  ex->ce_route = 1;
  // the CPU waited for both bring-up values, so no graphics batch needs an acquire to be ordered after them
  ex->ce_acq[0] = ex->ce_acq[1] = ex->ce_reserved;
  uint32_t et = gsp->ce_engine;
  fprintf(stderr, "libtinynv: host-to-device copies over %u bytes go to copy engine %#x (CE%u, runlist %u; compute is on "
                  "runlist %u) on a channel of their own (TINYNV_CE_ROUTE was asked for); self-check copy verified. "
                  "Ordering: %s\n",
          ex->inline_upload ? ex->inline_max : 0u, et, et >= 0x9 ? et - 0x9 : et, gsp->ce_runlist, gsp->channel_runlist,
          ex->ce_conservative ? "conservative (TINYNV_CE_CONSERVATIVE), every routed copy after all earlier work and all "
                                "later work after it"
                              : "per stream, with the default stream ordered against all of them");
  return 0;
}
