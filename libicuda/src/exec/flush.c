// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.

#include "exec_internal.h"


void exi_inline_pend_push(tinynv_exec_t *ex, uint64_t dst, const void *src, uint32_t len) {
  memcpy(ex->inline_pend_buf + ex->inline_pend_bytes, src, len);
  ex->inline_pend[ex->inline_pend_n].dst = dst;
  ex->inline_pend[ex->inline_pend_n].off = ex->inline_pend_bytes;
  ex->inline_pend[ex->inline_pend_n].len = len;
  ex->inline_pend_n++;
  ex->inline_pend_bytes += len;
}


static int inline_pend_fits(const tinynv_exec_t *ex, uint32_t len) {
  return ex->inline_pend_n < ex->inline_pend_max && ex->inline_pend_bytes + len <= ex->inline_pend_bytes_max;
}


static int chain_is_sound(tinynv_exec_t *ex, int n) {
  uint64_t base = ex->reserved - (uint64_t)n;
  for (int i = 0; i < n; i++) {
    const char *why = NULL;


    int stamped = ex->kprof_on && ex->chain[i].kslot < TINYNV_KPROF_SLOTS;
    int releases = ex->no_chain_deps ? 0 : (!ex->tail_release || stamped || i == n - 1);
    uint64_t want = base + 1 + (uint64_t)i;
    uint64_t next = ex->no_chain_deps ? 0 : (i + 1 < n ? ex->chain[i + 1].va : 0);
    if (tinynv_qmd_link_check(&ex->chain[i].qmd, releases, want, next, &why))
      return tinynv_fail("launch %d of %d in the chain is wrong: %s", i, n, why ? why : "unspecified");
  }
  return 0;
}


static uint32_t delta_span_dwords(uint32_t len) {
  uint32_t pieces = (len + TINYNV_INLINE_MAX - 1) / TINYNV_INLINE_MAX;
  return 8u * pieces + len / 4u;
}

int tinynv_delta_runs(const uint8_t *fresh, const uint8_t *last, uint32_t lo, uint32_t hi, uint32_t gap,
                      tinynv_delta_span_t *out, unsigned max, tinynv_delta_span_t *envelope) {


  unsigned n = 0;
  int over = 0;
  envelope->lo = hi;
  envelope->hi = lo;
  for (uint32_t j = lo; j < hi; j += 4) {
    if (!memcmp(fresh + j, last + j, 4)) continue;
    if (j < envelope->lo) envelope->lo = j;
    envelope->hi = j + 4;
    if (over) continue;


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
  ex->nchain = 0;


  if (ex->tail_release && !ex->no_chain_deps && ex->qmd_membar != TINYNV_QMD_MEMBAR_SYS &&
      tinynv_qmd_membar(&ex->chain[n - 1].qmd, TINYNV_QMD_MEMBAR_SYS))
    return -1;


  uint32_t ktail = ex->kprof_on ? ex->chain[n - 1].kslot : TINYNV_KPROF_SLOTS;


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


  if (chain_is_sound(ex, n)) return -1;


  for (int i = 0; i < n; i++) memcpy(ex->chain[i].host, ex->chain[i].qmd.b, TINYNV_QMD_BYTES);


  const uint64_t chain_upto = ex->reserved;


  ex->in_chain_flush = 1;


  uint64_t delta_lo = ex->region[AR_DESC].dirty_lo, delta_hi = ex->region[AR_DESC].dirty_hi;
  int delta_handled = 0;
  int fpath = 0;
  unsigned fflags = 0;


  unsigned delta_pend_n = 0;
  uint32_t delta_pend_dwords = 0;
  if (ex->delta_delivery && ex->region[AR_DESC].last_delivered && ex->arena_dma &&
      ex->wraps[AR_DESC] && delta_hi > delta_lo) {


    uint8_t *sh = ex->region[AR_DESC].shadow, *ld = ex->region[AR_DESC].last_delivered;


    int verbose = getenv("TINYNV_DELTA_VERBOSE") != NULL;


    static int seen;
    if (verbose && n >= 64) seen++;
    int diag = verbose && n >= 64 && seen > 30 && seen <= 33;
    unsigned ns = 0, changed = 0;
    uint32_t need_dwords = 0, need_bytes = 0, env_bytes = 0;
    int all_fit = 1;
    for (int i = 0; i < n; i++) {
      uint32_t lo = (uint32_t)(ex->chain[i].va - ex->region[AR_DESC].mem.va), hi = lo + ex->chain[i].len;


      unsigned room = TINYNV_DELTA_SPANS_MAX - ns - (unsigned)(n - 1 - i);
      if (room > TINYNV_DELTA_LAUNCH_RUNS_MAX) room = TINYNV_DELTA_LAUNCH_RUNS_MAX;
      tinynv_delta_span_t env;
      int k = tinynv_delta_runs(sh, ld, lo, hi, ex->delta_gap, ex->delta_span + ns, room, &env);
      if (env.hi <= env.lo) continue;
      uint32_t run_dwords = 0, run_bytes = 0;
      for (int r = 0; r < k; r++) {
        run_bytes += ex->delta_span[ns + r].hi - ex->delta_span[ns + r].lo;
        run_dwords += delta_span_dwords(ex->delta_span[ns + r].hi - ex->delta_span[ns + r].lo);
      }
      uint32_t env_dwords = delta_span_dwords(env.hi - env.lo);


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


    else if (verbose && n >= 64)
      fprintf(stderr, "libtinynv: delta flush #%d: %d launches, %u changed, genuine %u B, %u patches\n", seen, n, changed,
              need_bytes, ns);
    if (all_fit) {


      delta_pend_n = ns;
      delta_pend_dwords = need_dwords;


      tinynv_arena_mark(&ex->region[AR_DESC], delta_lo, delta_hi, chain_upto);
      ex->region[AR_DESC].dirty_lo = ex->region[AR_DESC].dirty_hi = 0;
      if (ns) {
        ex->hybrid_n++;
        ex->delta_n++;
        ex->delta_bytes += need_bytes;
        ex->delta_span_n += ns;
        ex->delta_pb_bytes += need_dwords * 4u;
      } else {


        ex->delta_skip_n++;
      }
      delta_handled = 1;
      fpath = ns ? 1 : 2;
    } else {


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


    memcpy((uint8_t *)ex->mirror.dma.va + lo, ex->region[AR_DESC].shadow + lo, (size_t)len);


    tinynv_arena_mark(&ex->region[AR_DESC], lo, lo + len, chain_upto);
    ex->region[AR_DESC].dirty_lo = ex->region[AR_DESC].dirty_hi = 0;


    ex->defer_ring = 1;
    fpath = 4;
    int rc = tinynv_exec_copy(ex, ex->region[AR_DESC].mem.va + lo, ex->mirror.va + lo, len);
    ex->defer_ring = 0;
    if (rc) return -1;
  }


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


  uint32_t want_dwords = (ex->no_chain_deps ? 48 + 4 * (uint32_t)n : 48) + (ex->profile ? 8u : 0u) +
                         (ktail < TINYNV_KPROF_SLOTS ? 8u : 0u) + delta_pend_dwords;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, want_dwords, &c, &va)) return -1;


  if (delta_pend_n) {
    const uint8_t *sh = ex->region[AR_DESC].shadow;
    for (unsigned s = 0; s < delta_pend_n; s++)


      for (uint32_t off = ex->delta_span[s].lo; off < ex->delta_span[s].hi; off += TINYNV_INLINE_MAX) {
        uint32_t len = ex->delta_span[s].hi - off;
        if (len > TINYNV_INLINE_MAX) len = TINYNV_INLINE_MAX;
        if (tinynv_cmd_inline_upload(&c, ex->region[AR_DESC].mem.va + off, sh + off, len)) return -1;
      }
  }


  if (tinynv_cmd_memory_barrier(&c)) return -1;
  if (ex->no_chain_deps) {


    for (int i = 0; i < n; i++) if (tinynv_cmd_launch(&c, ex->chain[i].va)) return -1;
    if (tinynv_cmd_release(&c, ex->sem.va + SEM_SLOT(0), chain_upto)) return -1;
  } else if (tinynv_cmd_launch(&c, ex->chain[0].va)) return -1;


  if (ex->profile && !ex->internal_work && tinynv_cmd_release_clocked(&c, ex->sem.va + SEM_TS_TAIL, chain_upto))
    return -1;


  if (ktail < TINYNV_KPROF_SLOTS && tinynv_cmd_release_clocked(&c, ex->kring.va + 16ull * ktail, chain_upto))
    return -1;
  ex->flush_lo = chain_upto - (uint64_t)n + 1;
  ex->flush_n = n;
  ex->pending_head_va = ex->chain[0].va;
  ex->pending_head_sum = exi_qmd_sum(ex->chain[0].host);
  ex->in_chain_flush = 0;


  if (!ex->internal_work) tinynv_exec_keepalive_release(ex, 0);
  ex->chain_submit = 1;
  int chain_rc = exi_submit_batch(ex, &ex->g->gsp.compute_q, &c, va, chain_upto, n);
  ex->chain_submit = 0;
  if (chain_rc) return -1;


  { PROF_START(ex); int bad = tinynv_gsp_poll(ex->g); PROF_END(ex, PROF_POLL);
    if (bad) return tinynv_fail("gsp-rm reported a fault, logged above"); }
  PROF_END(ex, PROF_FLUSH);
  return 0;
}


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
