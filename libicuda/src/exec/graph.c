// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.

#include "exec_internal.h"


#define TINYNV_GRAPH_BYTES (16u << 20)

int tinynv_exec_graph_begin(tinynv_exec_t *ex) {
  if (exi_refuse(ex)) return -1;
  if (!ex->graph_resident) return 1;
  if (!ex->tail_release || ex->no_chain_deps || ex->sync) return 1;
  if (ex->rec) return tinynv_fail("a token is already being recorded");
  if (tinynv_exec_flush(ex)) return -1;
  tinynv_graph_rec_t *r = calloc(1, sizeof(*r));
  if (!r) return tinynv_fail("out of memory for a recording");
  r->size = TINYNV_GRAPH_BYTES;
  if (ex->graph_pool_n) {
    ex->graph_pool_n--;
    r->mem = ex->graph_pool[ex->graph_pool_n].mem;
    r->mirror = ex->graph_pool[ex->graph_pool_n].mirror;
  } else {


    if (tinynv_mm_alloc_buffer(&ex->g->mm, r->size, 0, 0, 1, 1, 0, &r->mem)) { free(r); return -1; }
    if (tinynv_mm_alloc_buffer(&ex->g->mm, r->size, 1, 1, 1, 0, 0, &r->mirror)) { tinynv_vmap_free(&ex->g->mm, &r->mem); free(r); return -1; }
  }
  ex->rec = r;
  return 0;
}

void tinynv_exec_graph_free(tinynv_exec_t *ex, tinynv_graph_rec_t *r) {
  if (!r) return;
  if (!ex->torn_down) {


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
  if (exi_refuse(ex)) return -1;
  if (ex->rec) return tinynv_fail("a replay was asked for while a token is being recorded");
  if (!r || !r->sealed) return tinynv_fail("that recording was never sealed");
  if (tinynv_exec_flush(ex)) return -1;
  uint64_t at0 = ex->reserved + 1;
  if (at0 + (uint64_t)r->nchains > 0xffffffffull)
    return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at0);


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


    if (ex->graph_pace && k >= 2) {
      double t0 = exi_now();
      ex->defer_ring = 0;
      if (exi_ring(ex)) return -1;
      double next_probe = t0 + PROBE_AFTER_S;
      while (exi_sem_read_slot(ex, 0) < at0 + (uint64_t)k - 2) {
        double t = exi_now();
        if (t >= next_probe) {
          next_probe = t + PROBE_EVERY_S;
          if (tinynv_gpu_probe(ex->g, "a paced chain's health check")) {
            char why[200];
            snprintf(why, sizeof why, "%s", tinynv_last_error());
            return exi_poison(ex, "a paced replay stopped with %d of its %d chains handed over (%s)", k, r->nchains, why);
          }
        }
        if (t - t0 > 2.0)
          return exi_poison(ex, "the resident token's chain %d did not release in 2 s, with %d of its %d chains handed over",
                            k - 2, k, r->nchains);
      }
    }
    uint32_t want = 48u + (k == 0 ? (8u + qdw) * (uint32_t)r->nchains : 0u) + (ex->profile ? 16u : 0u);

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
  if (exi_refuse(ex)) return -1;
  tinynv_graph_rec_t *r = ex->rec;
  *out = NULL;
  if (!r) return tinynv_fail("no token is being recorded");
  ex->rec = NULL;
  int failed = r->failed, n = (int)r->n;
  if (failed || !n) {
    tinynv_exec_graph_free(ex, r);
    return failed ? -1 : tinynv_fail("the recording holds no launches");
  }
  { tinynv_graph_chain_t *ch = &r->chains[r->nchains - 1];
    ch->tail_va = (uint64_t)(r->prev_host - (uint8_t *)r->mirror.dma.va) + r->mem.va;
    ch->tail_qmd = r->prev_qmd; }


  r->handed = 1;
  if (tinynv_exec_copy(ex, r->mem.va, r->mirror.va, r->used)) { tinynv_exec_graph_free(ex, r); return -1; }
  r->sealed = 1;
  ex->graph_records++;
  *out = r;
  if (tinynv_exec_graph_launch(ex, r)) { *out = NULL; tinynv_exec_graph_free(ex, r); return -1; }
  return 0;
}
