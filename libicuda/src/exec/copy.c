// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.

#include "exec_internal.h"


static int poison_copy_command(tinynv_exec_t *ex) {
  char reason[200];
  snprintf(reason, sizeof reason, "%s", tinynv_last_error());
  return exi_poison(ex, "the copy batch could not be built (%s)", reason);
}

int tinynv_exec_copy(tinynv_exec_t *ex, uint64_t dst_va, uint64_t src_va, uint64_t bytes) {
  if (exi_refuse(ex)) return -1;
  if (!bytes) return 0;
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.copy_q, ex->profile ? 78 : 72, &c, &va)) return -1;


  if (ex->profile && tinynv_cmd_copy_timestamp(&c, ex->sem.va + SEM_TS_CSTART, ex->reserved + 1)) return poison_copy_command(ex);
  if (tinynv_cmd_copy(&c, dst_va, src_va, bytes)) return poison_copy_command(ex);
  return exi_run(ex, &ex->g->gsp.copy_q, &c, va);
}


static int ce_submit(tinynv_exec_t *ex, const uint64_t want[2], uint64_t dst, uint64_t src, uint64_t bytes) {
  uint64_t at = ex->ce_reserved + 1;
  if (at > 0xffffffffull) return tinynv_fail("the dedicated copy channel's timeline has run past 32 bits");
  unsigned slot = (unsigned)(at % TINYNV_CE_CMD_SLOTS);
  if (ex->ce_cmd_val[slot] && exi_ce_wait(ex, ex->ce_cmd_val[slot], 30.0)) return -1;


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
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (exi_submit(ex, &ex->g->gsp.ce_copy_q, ex->ce_cmd.va + (uint64_t)slot * CE_CMD_SLOT_BYTES, c.n)) return -1;
  ex->ce_reserved = at;
  ex->ce_cmd_val[slot] = at;
  ex->ce_acq_q[0] = acq[0];
  ex->ce_acq_q[1] = acq[1];
  return 0;
}


static int ce_prepare(tinynv_exec_t *ex) {
  if (exi_flush_held(ex)) return -1;
  return exi_ring(ex);
}


static int stage_claim(tinynv_exec_t *ex, int s) {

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
  if (exi_refuse(ex)) return -1;
  ex->claim_ext_n++;
  if (ex->stage_pend[0]) ex->claim_ext_blocked++;
  return stage_claim(ex, 0);
}
int tinynv_exec_stage_idle(tinynv_exec_t *ex) {
  if (exi_flush_held(ex)) return -1;
  ex->stage_pend[0] = ex->reserved;
  if (tinynv_exec_idle(ex)) return -1;
  ex->stage_pend[0] = 0;
  return 0;
}

int tinynv_exec_upload(tinynv_exec_t *ex, uint64_t dst_va, const void *src, size_t n) {
  if (exi_refuse(ex)) return -1;
  const uint8_t *p = src;


  if (ex->inline_upload && n && n <= ex->inline_max && !(n & 3u) && !(dst_va & 3u)) {


    if (ex->nchain && tinynv_exec_flush(ex)) return -1;


    if (ex->inline_pend_n == ex->inline_pend_max || ex->inline_pend_bytes + n > ex->inline_pend_bytes_max) {


      if (tinynv_exec_flush(ex)) return -1;
      if (ex->inline_pend_n) {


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


    if (ex->ce_route) {
      exi_note_q(exi_caller(ex), 0, ex->reserved + 1);
      uint64_t need = exi_caller_need_ce(ex);
      if (need > ex->inline_need_ce) ex->inline_need_ce = need;
    }
    exi_inline_pend_push(ex, dst_va, src, (uint32_t)n);
    ex->inline_n++;
    ex->inline_bytes += n;
    return 0;
  }
  ex->upload_ce_n++;
  ex->needs_wait = 1;


  if (!ex->stage[0].dma.va)
    return tinynv_fail("the copy staging buffer's host mapping is NULL at upload time on exec %p (gpu va %#llx) - "
                       "compare the exec pointer with the one that reported the buffer ready at startup: the same "
                       "pointer means the state was overwritten, a different one means this device was never set up",
                       (void *)ex, (unsigned long long)ex->stage[0].va);
  ex->up_calls++;
  { unsigned b = 0; for (size_t t = n; t >= (1u << 16) && b < 7; t >>= 2) b++; ex->up_hist[b]++; }


  int route = ex->ce_route && !ex->rec;
  if (route && ce_prepare(ex)) return -1;
  unsigned chunk_i = 0;
  for (size_t off = 0; off < n; off += STAGE_BYTES, chunk_i++) {
    size_t chunk = n - off < STAGE_BYTES ? n - off : STAGE_BYTES;
    int sb = chunk_i & 1;


    if (!ex->q_last[0]) ex->up_load_chunks++;
    else if (ex->q_last[0] > exi_sem_read_slot(ex, 0)) ex->up_busy_n++;
    else ex->up_idle_n++;
    ex->up_chunks++;


    double t2 = exi_now();
    if (ex->stage_single) sb = 0;
    ex->claim_up_n++;
    if (ex->stage_pend[sb]) ex->claim_up_blocked++;
    if (stage_claim(ex, sb)) return -1;
    double t0 = exi_now();
    memcpy(ex->stage[sb].dma.va, p + off, chunk);
    double t1 = exi_now();
    if (route) {


      uint64_t want[2];
      exi_caller_want_q(ex, want);
      if (ce_submit(ex, want, dst_va + off, ex->stage[sb].va, chunk)) return -1;
      exi_caller(ex)->ce = ex->ce_reserved;
      ex->stage_pend_ce[sb] = ex->ce_reserved;
      ex->ce_n++;
      ex->ce_bytes += chunk;
    } else {
    if (tinynv_exec_copy(ex, dst_va + off, ex->stage[sb].va, chunk)) { ex->stage_pend[sb] = ex->reserved; return -1; }


    ex->stage_pend[sb] = ex->q_last[1];
    }

    if (ex->stage_single) { if (tinynv_exec_idle(ex)) return -1; ex->stage_pend[sb] = 0; }
    ex->up_memcpy_s += t1 - t0; ex->up_submit_s += exi_now() - t1; ex->up_wait_s += t0 - t2;
  }
  return 0;
}


void tinynv_exec_set_internal(tinynv_exec_t *ex, int on) { ex->internal_work = on; }

uint64_t tinynv_exec_stage_va(const tinynv_exec_t *ex) { return ex->stage[0].va; }
void *tinynv_exec_stage_host(const tinynv_exec_t *ex) { return ex->stage[0].dma.va; }
size_t tinynv_exec_stage_bytes(void) { return STAGE_BYTES; }

int tinynv_exec_download(tinynv_exec_t *ex, void *dst, uint64_t src_va, size_t n) {
  if (exi_refuse(ex)) return -1;
  uint8_t *p = dst;
  for (size_t off = 0; off < n; off += STAGE_BYTES) {
    size_t chunk = n - off < STAGE_BYTES ? n - off : STAGE_BYTES;


    if (ex->download_sync_first && tinynv_exec_idle(ex)) return -1;


    if (ex->stage_pend_ce[0]) {
      if (exi_ce_wait(ex, ex->stage_pend_ce[0], 30.0)) return -1;
      ex->stage_pend_ce[0] = 0;
    }
    if (tinynv_exec_copy(ex, ex->stage[0].va, src_va + off, chunk)) { ex->stage_pend[0] = ex->reserved; return -1; }
    if (tinynv_exec_stage_idle(ex)) return -1;

    tinynv_note_host_write(p + off, chunk, "download: stage -> caller");
    memcpy(p + off, ex->stage[0].dma.va, chunk);
  }
  return 0;
}


int tinynv_exec_zero(tinynv_exec_t *ex, uint64_t va, uint64_t bytes) {
  if (exi_refuse(ex)) return -1;
  if (!bytes) return 0;
  uint64_t chunk = ex->stage[0].size < bytes ? ex->stage[0].size : bytes;
  if (stage_claim(ex, 0)) return -1;
  memset(ex->stage[0].dma.va, 0, (size_t)chunk);
  if (tinynv_exec_copy(ex, va, ex->stage[0].va, chunk)) { ex->stage_pend[0] = ex->reserved; return -1; }
  if (tinynv_exec_stage_idle(ex)) return -1;
  if (bytes == chunk) return 0;
  for (uint64_t off = chunk; off < bytes; off += chunk) {
    uint64_t n = bytes - off < chunk ? bytes - off : chunk;
    if (tinynv_exec_copy(ex, va + off, va, n)) return -1;
  }
  return tinynv_exec_idle(ex);
}

void tinynv_exec_release_parked(tinynv_exec_t *ex) {
  while (ex->nparked > 0) tinynv_vmap_free(&ex->g->mm, &ex->parked[--ex->nparked]);
}

int tinynv_exec_alloc_zeroed(tinynv_exec_t *ex, uint64_t bytes, tinynv_vmap_t *out) {
  memset(out, 0, sizeof *out);
  if (exi_refuse(ex)) return TINYNV_EXEC_ALLOC_DIRTY;
  tinynv_vmap_t m;
  if (tinynv_mm_alloc_buffer(&ex->g->mm, bytes, 0, 0, 0, 1, 0, &m)) return TINYNV_EXEC_ALLOC_NOMEM;
  if (!tinynv_exec_zero(ex, m.va, m.size)) {
    tinynv_exec_release_parked(ex);
    *out = m;
    return 0;
  }
  char why[256];
  snprintf(why, sizeof why, "%s", tinynv_last_error());
  const char *cause = "the new memory could not be zeroed, so it is not handed out. Zeroing waits for every launch and "
                      "copy already queued on the gpu, up to 30 s a wait, so a kernel that runs longer ends here";
  if (ex->nparked < TINYNV_EXEC_PARKED_MAX) {
    ex->parked[ex->nparked++] = m;
    tinynv_fail("%s. The %llu byte mapping stays mapped and is freed by the next cudaMalloc or cudaFree that finds the "
                "gpu idle (%s)", cause, (unsigned long long)m.size, why);
  } else {
    tinynv_fail("%s. The %llu byte mapping is leaked until the process exits: %d earlier ones already wait to be freed "
                "(%s)", cause, (unsigned long long)m.size, ex->nparked, why);
  }
  return TINYNV_EXEC_ALLOC_DIRTY;
}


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


  uint32_t cls = ex->g->dev.class_dma_copy;
  { const char *cs = getenv("TINYNV_CE_CLASS"); if (cs) cls = (uint32_t)strtoul(cs, NULL, 0); }
  tinynv_cmdbuf_t c = {.words = (uint32_t *)host, .n = 0, .cap = CE_CMD_SLOT_BYTES / 4};
  int bad = tinynv_cmd_copy_setup(&c, ex->sem.va + SEM_CE, 0, cls);
  if (!bad) { __atomic_thread_fence(__ATOMIC_SEQ_CST); bad = exi_submit(ex, &gsp->ce_copy_q, ex->ce_cmd.va, c.n); }
  if (!bad) { ex->ce_reserved = 1; ex->ce_cmd_val[0] = 1; bad = exi_ce_wait(ex, 1, 2.0); }


  int mismatch = 0;
  if (!bad) {
    uint32_t *src = (uint32_t *)(host + CE_CHECK_OFF), *dst = (uint32_t *)(host + CE_CHECK_OFF + CE_CHECK_BYTES);
    for (uint32_t i = 0; i < CE_CHECK_BYTES / 4; i++) src[i] = 0x9E3779B1u * (i + 1);
    bad = ce_submit(ex, ex->q_last, ex->ce_cmd.va + CE_CHECK_OFF + CE_CHECK_BYTES, ex->ce_cmd.va + CE_CHECK_OFF,
                    CE_CHECK_BYTES);
    if (!bad) bad = exi_ce_wait(ex, ex->ce_reserved, 2.0);
    if (!bad) mismatch = memcmp(src, dst, CE_CHECK_BYTES) != 0;
  }

  if (bad && tinynv_gpu_lost(ex->g) && !ex->poisoned) {
    char reason[200];
    snprintf(reason, sizeof reason, "%s", tinynv_last_error());
    exi_poison(ex, "the gpu was lost during copy-channel bring-up (%s)", reason);
  }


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
