// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.

#include "exec_internal.h"


int exi_arena_fits(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align) {
  int wrap = 0;
  tinynv_arena_place(&ex->region[r], bytes, align, &wrap);
  return !wrap;
}


static int push_shadow(tinynv_exec_t *ex) {
  if (!ex->arena_vram) return 0;


  for (int r = 0; r < 2; r++) {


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


    if (r == AR_DESC && ex->nchain) {
      tinynv_fail("scratch wrapped with %d launches still unsubmitted", ex->nchain);
      return NULL;
    }


    push_shadow(ex);
    if (tinynv_exec_flush(ex)) return NULL;


    if (r == AR_DESC && ex->reserved > TINYNV_EXEC_REBASE_AT) {
      double t0 = exi_now();
      if (tinynv_exec_idle(ex)) return NULL;
      ex->wrap_wait_ns += (uint64_t)((exi_now() - t0) * 1e9);
      ex->reserved = ex->timeline = 0;
      ex->q_last[0] = ex->q_last[1] = 0;
      ex->sem_high[0] = ex->sem_high[1] = 0;
      ex->last_q = NULL;
      ex->ntrail = 0;
      ex->flush_lo = ex->flush_n = 0;


      for (int i = 0; i < 2; i++) memset(ex->region[i].seg_value, 0, sizeof ex->region[i].seg_value);


      memset(ex->sem.dma.va, 0, (size_t)ex->sem.size);


      if (ex->ce_route) {
        memcpy((uint8_t *)ex->sem.dma.va + SEM_CE, &ex->ce_reserved, sizeof(ex->ce_reserved));
        ex->ce_acq_q[0] = ex->ce_acq_q[1] = 0;
      }
      ex->ce_epoch++;
      ex->leg.q[0] = ex->leg.q[1] = 0;
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }


    off = tinynv_arena_place(rg, bytes, align, &wrap);
    if (wrap) {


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


  uint64_t want = tinynv_arena_enter(rg, off, bytes);
  if (want && !exi_sem_reached(ex, want)) {
    double t0 = exi_now();
    if (tinynv_exec_wait(ex, want, 30.0)) return NULL;
    ex->wrap_wait_ns += (uint64_t)((exi_now() - t0) * 1e9);
    ex->seg_waits++;
  }
  *va = rg->mem.va + off;
  tinynv_arena_take(rg, off, bytes);


  return rg->shadow ? rg->shadow + off : (uint8_t *)rg->mem.dma.va + off;
}

static uint32_t *cmd_space(tinynv_exec_t *ex, uint32_t dwords, uint64_t *va) {
  return exi_arena(ex, AR_CMD, (uint64_t)dwords * 4, 4, va);
}


int exi_batch_begin(tinynv_exec_t *ex, tinynv_queue_t *q, uint32_t dwords, tinynv_cmdbuf_t *c, uint64_t *va) {


  if (tinynv_exec_flush(ex)) return -1;


  if (q == &ex->g->gsp.copy_q && ex->inline_pend_n && !ex->in_chain_flush) {
    uint64_t iva;
    tinynv_cmdbuf_t ic;
    if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &ic, &iva)) return -1;
    ex->submitting_inline = 1;
    int rc = exi_run(ex, &ex->g->gsp.compute_q, &ic, iva);
    ex->submitting_inline = 0;
    if (rc) return -1;
  }


  int head_ts = ex->profile && ex->refill_pending && q != &ex->g->gsp.copy_q;


  uint32_t inl = 0;
  if (q != &ex->g->gsp.copy_q)
    for (unsigned i = 0; i < ex->inline_pend_n; i++) inl += TINYNV_INLINE_DWORDS(ex->inline_pend[i].len);

  uint32_t sq = q != &ex->g->gsp.copy_q && !ex->sync && ex->q_last[0] ? 6u : 0u;


  uint64_t ce_need = 0;
  if (ex->ce_route && !(ex->in_chain_flush && q == &ex->g->gsp.copy_q)) {
    int compute = q != &ex->g->gsp.copy_q;
    if (ex->ce_conservative) ce_need = ex->ce_reserved;
    else ce_need = ex->in_chain_flush ? ex->chain_need_ce : exi_caller_need_ce(ex);
    if (compute && ex->inline_need_ce > ce_need) ce_need = ex->inline_need_ce;
    if (compute && ex->in_chain_flush) ex->chain_need_ce = 0;
    if (ce_need > ex->ce_reserved) ce_need = ex->ce_reserved;
    if (ce_need <= ex->ce_acq[q == &ex->g->gsp.copy_q]) ce_need = 0;
  }
  uint32_t cq = ce_need ? 6u : 0u;


  uint32_t *w = cmd_space(ex, dwords + inl + sq + cq + (head_ts ? 12u : 0u), va);
  if (!w) {
    char why[200];
    snprintf(why, sizeof why, "%s", tinynv_last_error());
    exi_poison(ex, "a batch could not get its command space (%s)", why);
    return -1;
  }
  ex->batch_open++;
  *c = (tinynv_cmdbuf_t){.words = w, .n = 0, .cap = dwords + inl + sq + cq + (head_ts ? 12u : 0u)};


  if (head_ts && tinynv_cmd_timestamp(c, ex->sem.va + SEM_TS_PRE, ex->reserved + 1)) return -1;
  ex->pending_acquire = ex->pending_acquire_other = 0;
  int qi = q == &ex->g->gsp.copy_q;
  if (!ex->sync && ex->last_q && ex->last_q != q) {


    int other = !qi;
    if (ex->q_last[other]) {
      if (tinynv_cmd_wait(c, ex->sem.va + SEM_SLOT(other), ex->q_last[other])) return -1;
      ex->pending_acquire_other = ex->q_last[other];
    }
  }


  if (sq) {
    if (tinynv_cmd_wait(c, ex->sem.va + SEM_SLOT(0), ex->q_last[0])) return -1;
    ex->pending_acquire = ex->q_last[0];
  }


  if (ce_need) {
    if (tinynv_cmd_wait(c, ex->sem.va + SEM_CE, ce_need)) return -1;
    ex->ce_acq[qi] = ce_need;
  }


  if (q != &ex->g->gsp.copy_q && ex->inline_pend_n) {
    for (unsigned i = 0; i < ex->inline_pend_n; i++)
      if (tinynv_cmd_inline_upload(c, ex->inline_pend[i].dst, ex->inline_pend_buf + ex->inline_pend[i].off,
                                   ex->inline_pend[i].len))
        return -1;
    ex->inline_batches_saved += ex->inline_pend_n;
    ex->inline_pend_n = 0;
    ex->inline_pend_bytes = 0;
    ex->inline_need_ce = 0;
  }
  if (q != &ex->g->gsp.copy_q) ex->after_stall = 0;
  ex->last_q = q;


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


    ex->refill_submit_open = 1;
  }
  return 0;
}


int exi_submit_batch(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va, uint64_t upto,
                       int links) {
  if (ex->batch_open > 0) ex->batch_open--;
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


  for (int r = 0; r < 2; r++) tinynv_arena_submitted(&ex->region[r], upto);
  { PROF_START(ex); int pushed = push_shadow(ex); PROF_END(ex, PROF_PUSH);
    if (pushed) { char why[200]; snprintf(why, sizeof why, "%s", tinynv_last_error());
                  return exi_poison(ex, "a batch's command bytes did not reach video memory (%s)", why); } }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  { PROF_START(ex);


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


  if (ex->refill_submit_open && ex->refill_submit_from > 0.0) {
    ex->refill_submit_ns += (uint64_t)((exi_now() - ex->refill_submit_from) * 1e9);
    ex->refill_submit_n++;
    ex->refill_submit_open = 0;
    ex->refill_submit_from = 0.0;
  }


  if (ex->in_chain_flush && q == &ex->g->gsp.compute_q)
    return tinynv_fail("a compute batch was submitted inside a chain flush: it takes timeline value %llu and the "
                       "chain handed over after it releases a lower one, so the timeline would go backwards by the "
                       "length of the chain", (unsigned long long)upto);
  if (!ex->submitting_inline && !ex->internal_work) ex->needs_wait = 1;


  if (ex->ce_route && !ex->in_chain_flush && !ex->chain_submit && !ex->submitting_inline)
    exi_note_q(exi_caller(ex), q == &ex->g->gsp.copy_q, upto);
  if (upto > ex->timeline) ex->timeline = upto;
  ex->q_last[q == &ex->g->gsp.copy_q] = upto;
  return ex->sync ? tinynv_exec_wait(ex, upto, 30.0) : 0;
}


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


  uint64_t at = ex->reserved + 1;


  if (at > 0xffffffffull) return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at);
  int is_copy = q == &ex->g->gsp.copy_q;
  uint64_t slot = ex->sem.va + SEM_SLOT(is_copy);


  if (ex->profile && is_copy && tinynv_cmd_copy_timestamp(c, ex->sem.va + SEM_TS_COPY, at)) return -1;
  if (is_copy ? tinynv_cmd_copy_release(c, slot, at)
              : (ex->profile ? tinynv_cmd_release_clocked(c, slot, at) : tinynv_cmd_release(c, slot, at)))
    return -1;
  ex->reserved = at;
  return exi_submit_batch(ex, q, c, cmdbuf_va, at, 0);
}
