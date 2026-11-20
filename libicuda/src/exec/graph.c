// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: graphs: recording, sealing, launch, pacing, free, and the pool.
#include "exec_internal.h"



// TINYNV_GRAPH_RESIDENT - a recorded token, kept resident and run as one chain.
//
// Why this exists: with the delta path a decode's descriptors are byte-identical from one token to the next (every
// chain after the first patches 29 dwords, which is none), yet each token still costs thirteen chain hand-overs, each
// a submit with a fence read and an engine pickup of ~40 us, and the engine cannot start until the first chain of
// 128 is built. A caller that captures its token (ggml's CUDA-graph path) says in advance which launches a token is;
// the driver records them once into a region of their own, links all of them into one chain, and every replay is
// one batch: the tail's release payload patched inline, an acquire on the previous work, the launch of the head.
//
// What a replay does not do is check that the caller's kernels still want what was recorded; that is the caller's
// contract (CUDA's too), and ggml re-captures when a node's properties change.
#define TINYNV_GRAPH_BYTES (16u << 20)

int tinynv_exec_graph_begin(tinynv_exec_t *ex) {
  if (exi_refuse(ex)) return -1;   // D-H5
  if (!ex->graph_resident) return 1;
  if (!ex->tail_release || ex->no_chain_deps || ex->sync) return 1;   // the chain shape a recording relies on
  if (ex->rec) return tinynv_fail("a token is already being recorded");
  if (tinynv_exec_flush(ex)) return -1;   // the caller's launches built before the recording are handed over first
  tinynv_graph_rec_t *r = calloc(1, sizeof(*r));
  if (!r) return tinynv_fail("out of memory for a recording");
  r->size = TINYNV_GRAPH_BYTES;
  if (ex->graph_pool_n) {
    ex->graph_pool_n--;
    r->mem = ex->graph_pool[ex->graph_pool_n].mem;
    r->mirror = ex->graph_pool[ex->graph_pool_n].mirror;
  } else {
    // Mapped as the arena's descriptor region is: video memory, uncached, so the engine reads what the copy engine and
    // the inline patches wrote and not a line it cached on the previous replay.
    if (tinynv_mm_alloc_buffer(&ex->g->mm, r->size, 0, 0, 1, 1, 0, &r->mem)) { free(r); return -1; }
    if (tinynv_mm_alloc_buffer(&ex->g->mm, r->size, 1, 1, 1, 0, 0, &r->mirror)) { tinynv_vmap_free(&ex->g->mm, &r->mem); free(r); return -1; }
  }
  ex->rec = r;
  return 0;
}

void tinynv_exec_graph_free(tinynv_exec_t *ex, tinynv_graph_rec_t *r) {
  if (!r) return;
  if (!ex->torn_down) {
    // D-H6: the engine may still be reading it - the seal's copy as well as a replay, which is why `handed` and not
    // `launches` decides - so it is drained before the memory is reused or unmapped. A drain that fails leaves what
    // the engine still owes unknown: the memory is leaked rather than handed to the next recording, and the exec is
    // poisoned so nothing is built on top of it.
    if (r->handed && tinynv_exec_idle(ex)) {
      exi_poison(ex, "a recording's memory could not be drained before its reuse (%s); its %llu MB are leaked",
                 tinynv_last_error(), (unsigned long long)((r->mem.size + r->mirror.size) >> 20));
      free(r);
      return;
    }
    if (r->mem.size && r->mirror.size && ex->graph_pool_n < 4) {
      ex->graph_pool[ex->graph_pool_n].mem = r->mem;
      ex->graph_pool[ex->graph_pool_n].mirror = r->mirror;
      ex->graph_pool_n++;
    } else {
      if (r->mem.size) tinynv_vmap_free(&ex->g->mm, &r->mem);
      if (r->mirror.size) tinynv_vmap_free(&ex->g->mm, &r->mirror);
    }
  }
  free(r);
}

int tinynv_exec_graph_launch(tinynv_exec_t *ex, tinynv_graph_rec_t *r) {
  if (exi_refuse(ex)) return -1;   // D-H5
  if (ex->rec) return tinynv_fail("a replay was asked for while a token is being recorded");
  if (!r || !r->sealed) return tinynv_fail("that recording was never sealed");
  if (tinynv_exec_flush(ex)) return -1;   // launches the caller built before this replay go first
  uint64_t at0 = ex->reserved + 1;
  if (at0 + (uint64_t)r->nchains > 0xffffffffull)
    return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at0);
  // Every chain's tail releases its own value, so the chain after it can acquire on it: the tails are patched with
  // this replay's values in a copy of each descriptor, and all of them are carried into video memory by the first
  // batch, ahead of every launch. A releasing descriptor keeps the system-scope barrier whatever the knob asked.
  const uint32_t qdw = (uint32_t)TINYNV_QMD_BYTES / 4u;
  tinynv_qmd_t tails[TINYNV_GRAPH_CHAINS];
  for (int k = 0; k < r->nchains; k++) {
    tails[k] = r->chains[k].tail_qmd;
    if (tinynv_qmd_release(&tails[k], ex->sem.va + SEM_SLOT(0), at0 + (uint64_t)k, ex->profile ? 1 : 0) < 0)
      return tinynv_fail("the recording's chain %d has no free release slot", k);
    if (ex->qmd_membar != TINYNV_QMD_MEMBAR_SYS && tinynv_qmd_membar(&tails[k], TINYNV_QMD_MEMBAR_SYS)) return -1;
  }
  tinynv_exec_keepalive_release(ex, 0);
  for (int k = 0; k < r->nchains; k++) {
    uint64_t va, at = at0 + (uint64_t)k;
    tinynv_cmdbuf_t c;
    // TINYNV_GRAPH_PACE: hand chain k over only once chain k-2 has released, the way the ordinary path's build
    // time paces it - a measurement of whether batches queued far ahead cost the engine (their acquires poll host
    // memory across the link for the whole of the chain before them). One chain of lookahead, like the host has.
    if (ex->graph_pace && k >= 2) {
      double t0 = exi_now();
      if (tinynv_submit_ring(ex->g)) return -1;   // what is staged must be announced before anything is waited for
      double next_probe = t0 + PROBE_AFTER_S;
      while (exi_sem_read_slot(ex, 0) < at0 + (uint64_t)k - 2) {
        double t = exi_now();
        if (t >= next_probe) { next_probe = t + PROBE_EVERY_S; if (tinynv_gpu_probe(ex->g, "a paced chain's health check")) return -1; }
        if (t - t0 > 2.0) return tinynv_fail("the resident token's chain %d did not release in 2 s", k - 2);
      }
    }
    uint32_t want = 48u + (k == 0 ? (8u + qdw) * (uint32_t)r->nchains : 0u) + (ex->profile ? 16u : 0u);
    // All but the last chain's batch are staged: one fence read and one doorbell announce the whole token.
    ex->defer_ring = k < r->nchains - 1;
    if (exi_batch_begin(ex, &ex->g->gsp.compute_q, want, &c, &va)) { ex->defer_ring = 0; return -1; }
    if (k == 0)
      for (int i = 0; i < r->nchains; i++)
        if (tinynv_cmd_inline_upload(&c, r->chains[i].tail_va, tails[i].b, TINYNV_QMD_BYTES)) { ex->defer_ring = 0; return -1; }
    if (!ex->sync && ex->q_last[0]) {
      if (tinynv_cmd_wait(&c, ex->sem.va + SEM_SLOT(0), ex->q_last[0])) { ex->defer_ring = 0; return -1; }
      ex->pending_acquire = ex->q_last[0];
    }
    if (tinynv_cmd_memory_barrier(&c)) { ex->defer_ring = 0; return -1; }
    if (tinynv_cmd_launch(&c, r->chains[k].head_va)) { ex->defer_ring = 0; return -1; }
    if (ex->profile && k == r->nchains - 1 && tinynv_cmd_release_clocked(&c, ex->sem.va + SEM_TS_TAIL, at)) { ex->defer_ring = 0; return -1; }
    if (ex->profile && k < 64 && tinynv_cmd_release_clocked(&c, ex->sem.va + SEM_TS_CHAIN(k), at)) { ex->defer_ring = 0; return -1; }
    ex->reserved = at;
    ex->flush_lo = at;
    ex->flush_n = (int)r->chains[k].n;
    ex->pending_head_va = r->chains[k].head_va;
    ex->pending_head_sum = exi_qmd_sum(r->chains[k].head_host);
    if (exi_submit_batch(ex, &ex->g->gsp.compute_q, &c, va, at, (int)r->chains[k].n)) { ex->defer_ring = 0; return -1; }
  }
  ex->defer_ring = 0;
  { PROF_START(ex); int bad = tinynv_gsp_poll(ex->g); PROF_END(ex, PROF_POLL);
    if (bad) return tinynv_fail("gsp-rm reported a fault, logged above"); }
  r->launches++;
  ex->graph_replays++;
  if (ex->profile) { ex->graph_last_at0 = at0; ex->graph_last_n = r->nchains < 64 ? r->nchains : 64; }
  return 0;
}

int tinynv_exec_graph_end(tinynv_exec_t *ex, tinynv_graph_rec_t **out) {
  if (exi_refuse(ex)) return -1;   // D-H5
  tinynv_graph_rec_t *r = ex->rec;
  *out = NULL;
  if (!r) return tinynv_fail("no token is being recorded");
  ex->rec = NULL;
  int failed = r->failed, n = (int)r->n;
  if (failed || !n) {
    tinynv_exec_graph_free(ex, r);
    return failed ? -1 : tinynv_fail("the recording holds no launches");
  }
  { tinynv_graph_chain_t *ch = &r->chains[r->nchains - 1];   // the last chain ends at the last descriptor
    ch->tail_va = (uint64_t)(r->prev_host - (uint8_t *)r->mirror.dma.va) + r->mem.va;
    ch->tail_qmd = r->prev_qmd; }
  // The descriptors cross the link once, by the copy engine; every replay reads them from video memory. The first
  // replay's batch acquires on this copy through batch_begin, which orders a compute batch after the copy queue.
  r->handed = 1;   // from here a submitted copy may be reading the mirror and writing the memory (D-H6)
  if (tinynv_exec_copy(ex, r->mem.va, r->mirror.va, r->used)) { tinynv_exec_graph_free(ex, r); return -1; }
  r->sealed = 1;
  ex->graph_records++;
  *out = r;
  if (tinynv_exec_graph_launch(ex, r)) { *out = NULL; tinynv_exec_graph_free(ex, r); return -1; }
  return 0;
}
