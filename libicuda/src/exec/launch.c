// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.

#include "exec_internal.h"


int tinynv_exec_launch(tinynv_exec_t *ex, uint64_t qmd_va) {
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va)) return -1;

  if (tinynv_cmd_memory_barrier(&c)) return -1;
  if (tinynv_cmd_launch(&c, qmd_va)) return -1;
  return exi_run(ex, &ex->g->gsp.compute_q, &c, va);
}


int tinynv_exec_ensure_local_memory(tinynv_exec_t *ex, uint32_t per_thread) {
  if (exi_refuse(ex)) return -1;
  if (per_thread <= ex->slm_per_thread) return 0;
  uint64_t want = ((uint64_t)per_thread + 31) & ~31ull;
  if (want > TINYNV_SLM_MAX_PER_THREAD)
    return tinynv_fail("a kernel asks for %u bytes of local memory a thread; the most a thread can have is %u", per_thread,
                       (unsigned)TINYNV_SLM_MAX_PER_THREAD);

  tinynv_gsp_t *gsp = &ex->g->gsp;
  tinynv_die_t die = {.num_gpcs = gsp->max_gpcs, .num_tpc_per_gpc = gsp->max_tpc_per_gpc,
                      .num_sm_per_tpc = gsp->max_sm_per_tpc, .max_warps_per_sm = gsp->max_warps_per_sm};
  uint64_t per_tpc = 0, total = tinynv_local_memory_size(&die, (uint32_t)want, &per_tpc);

  tinynv_vmap_t slm;
  if (tinynv_mm_alloc_buffer(&ex->g->mm, total, 0, 0, 0, 1, 0, &slm)) return -1;

  if (tinynv_exec_idle(ex)) { tinynv_vmap_free(&ex->g->mm, &slm); return -1; }

  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va) || tinynv_cmd_local_memory(&c, slm.va, per_tpc) ||
      exi_run(ex, &ex->g->gsp.compute_q, &c, va))
    return exi_poison(ex, "the engine could not be moved to new local memory (%s); where it points is unknown, so both "
                          "ranges are leaked", tinynv_last_error());
  tinynv_vmap_t old = ex->slm;
  ex->slm = slm;
  ex->slm_per_thread = (uint32_t)want;
  tinynv_vmap_free(&ex->g->mm, &old);
  return 0;
}


#define IMAGE_GUARD 0x1000

int tinynv_exec_load(tinynv_exec_t *ex, const tinynv_cubin_t *cb, const char *kernel, tinynv_exec_module_t *out) {
  if (exi_refuse(ex)) return -1;
  memset(out, 0, sizeof(*out));
  if (tinynv_cubin_image(cb, kernel, 1, &out->layout)) return -1;
  uint64_t bytes = ((out->layout.len + 0xfff) & ~0xfffull) + IMAGE_GUARD;
  {
    char tg[56];
    snprintf(tg, sizeof(tg), "image %.48s", kernel);
    tinynv_va_tag_set(tg);
  }
  int img_rc = tinynv_mm_alloc_buffer(&ex->g->mm, bytes, 0, 0, 0, 1, 0, &out->mem);
  tinynv_va_tag_set(NULL);
  if (img_rc) { tinynv_image_free(&out->layout); return -1; }
  if (tinynv_image_relocate(&out->layout, out->mem.va)) { tinynv_exec_unload(&ex->g->mm, out); return -1; }
  if (tinynv_exec_upload(ex, out->mem.va, out->layout.bytes, out->layout.len) ||


      tinynv_exec_zero(ex, out->mem.va + out->layout.len, bytes - out->layout.len)) {


    if (tinynv_exec_idle(ex)) {
      exi_poison(ex, "a failed module load could not be drained (%s); its %llu byte image is leaked",
                 tinynv_last_error(), (unsigned long long)bytes);
      tinynv_image_free(&out->layout);
      memset(out, 0, sizeof(*out));
      return -1;
    }
    tinynv_exec_unload(&ex->g->mm, out);
    return -1;
  }


  {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < cb->len; i++) { h ^= cb->img[i]; h *= 1099511628211ULL; }
    fprintf(stderr, "tinynv: IMAGE PLACED %s [%#llx, %#llx) text +%#llx, cubin %zu bytes fnv1a64 %016llx\n", kernel,
            (unsigned long long)out->mem.va, (unsigned long long)(out->mem.va + out->layout.len),
            (unsigned long long)out->layout.text_off, cb->len, (unsigned long long)h);
  }
  return 0;
}

void tinynv_exec_unload(tinynv_mm_t *mm, tinynv_exec_module_t *m) {

  tinynv_vmap_free(mm, &m->mem);
  tinynv_image_free(&m->layout);
  memset(m, 0, sizeof(*m));
}


uint32_t tinynv_exec_test_barriers_force;


static int build_qmd(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k, const uint32_t grid[3],
                     const uint32_t block[3], uint32_t dyn_smem, uint32_t cbuf0_bytes, uint64_t qmd_va, uint64_t slot,
                     tinynv_qmd_t *out) {
  tinynv_gsp_t *gsp = &ex->g->gsp;
  tinynv_qmd_t q;
  memset(&q, 0, sizeof(q));

  uint64_t shmem = ((uint64_t)0x400 + k->static_smem + dyn_smem + 127) & ~127ull;
  if (shmem > TINYNV_SMEM_MAX_CARVEOUT)
    return tinynv_fail("kernel %s wants %llu bytes of shared memory (%u static, %u dynamic); no carveout is that large",
                       k->name, (unsigned long long)shmem, k->static_smem, dyn_smem);


  q.v3 = ex->g->dev.class_compute < TINYNV_CLASS_COMPUTE_BLACKWELL_A;
  tinynv_qmd_program_t prog = {.regs = k->regs,


                               .shmem = (uint32_t)shmem,
                               .slm_per_thread = ex->slm_per_thread,
                               .prog_size = (uint32_t)k->text_size,
                               .sass_version = tinynv_sass_version(gsp->sm_version),
                               .barriers = tinynv_exec_test_barriers_force ? tinynv_exec_test_barriers_force : k->num_barriers};

  if (prog.barriers > 31) return tinynv_fail("kernel %s declares %u barriers; the descriptor holds at most 31", k->name, prog.barriers);
  tinynv_qmd_launch_t l = {.program_addr = m->mem.va + m->layout.text_off};
  for (int i = 0; i < 3; i++) { l.grid[i] = grid[i]; l.block[i] = block[i]; }


  prog.constbuf_used[0] = 1;


  prog.membar = ex->tail_release ? ex->qmd_membar : TINYNV_QMD_MEMBAR_SYS;
  prog.invalidate = ex->qmd_invalidate;


  prog.constbuf_size[0] = m->layout.constbuf[0].used && m->layout.constbuf[0].size < cbuf0_bytes
                              ? (uint32_t)m->layout.constbuf[0].size : cbuf0_bytes;
  l.constbuf_addr[0] = qmd_va + slot;
  l.constbuf_set[0] = 1;
  for (int i = 1; i < TINYNV_QMD_CONSTBUFS; i++) {
    if (!m->layout.constbuf[i].used) continue;
    prog.constbuf_used[i] = 1;
    prog.constbuf_size[i] = (uint32_t)m->layout.constbuf[i].size;
    l.constbuf_addr[i] = m->mem.va + m->layout.constbuf[i].off;
    l.constbuf_set[i] = 1;
  }

  int rc = tinynv_qmd_program(&q, &prog) || tinynv_qmd_launch(&q, &l);
  if (!rc && q.overlaps) rc = tinynv_fail("%u bits of the descriptor were claimed twice", q.overlaps);
  if (rc) return -1;
  *out = q;
  return 0;
}


static int rec_launch(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k, const uint32_t grid[3],
                      const uint32_t block[3], uint32_t dyn_smem, const void *params, size_t params_len, uint32_t cbuf0_bytes) {
  tinynv_graph_rec_t *r = ex->rec;
  const uint64_t slot = TINYNV_QMD_SLOT_BYTES, need = slot + cbuf0_bytes;
  uint64_t off = (r->used + 255) & ~255ull;
  if (off + need > r->size) {
    r->failed = 1;
    return tinynv_fail("the recorded token does not fit its resident region (%llu MB, %u launches so far)",
                       (unsigned long long)(r->size >> 20), r->n);
  }
  uint8_t *host = (uint8_t *)r->mirror.dma.va + off;
  uint64_t qmd_va = r->mem.va + off;
  tinynv_qmd_t q;
  if (build_qmd(ex, m, k, grid, block, dyn_smem, cbuf0_bytes, qmd_va, slot, &q)) { r->failed = 1; return -1; }
  tinynv_graph_chain_t *ch = r->nchains ? &r->chains[r->nchains - 1] : NULL;
  if (ch && ch->n >= (uint32_t)ex->chain_max) {

    ch->tail_va = r->used ? (uint64_t)(r->prev_host - (uint8_t *)r->mirror.dma.va) + r->mem.va : 0;
    ch->tail_qmd = r->prev_qmd;
    ch = NULL;
  }
  if (ch) {

    if (tinynv_qmd_chain(&r->prev_qmd, qmd_va, ex->chain_prefetch)) { r->failed = 1; return -1; }
    memcpy(r->prev_host, r->prev_qmd.b, TINYNV_QMD_BYTES);
  } else {
    if (r->nchains == TINYNV_GRAPH_CHAINS) { r->failed = 1; return tinynv_fail("the recorded token has more than %d chains", TINYNV_GRAPH_CHAINS); }
    ch = &r->chains[r->nchains++];
    memset(ch, 0, sizeof(*ch));
    ch->head_va = qmd_va;
    ch->head_host = host;
  }
  ch->n++;
  memcpy(host, q.b, TINYNV_QMD_BYTES);
  memset(host + TINYNV_QMD_BYTES, 0, slot - TINYNV_QMD_BYTES);
  tinynv_qmd_cbuf0((uint32_t *)(host + slot), cbuf0_bytes / 4, q.v3, TINYNV_SHARED_WINDOW, TINYNV_LOCAL_WINDOW, grid, block);
  if (params_len) memcpy(host + slot + k->param_base, params, params_len);
  r->prev_qmd = q;
  r->prev_host = host;
  r->n++;
  r->used = off + need;
  return 0;
}

int tinynv_exec_run(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k, const uint32_t grid[3],
                    const uint32_t block[3], uint32_t dyn_smem, const void *params, size_t params_len) {
  if (exi_refuse(ex)) return -1;
  int tinynv_exec_run_inner(tinynv_exec_t *, tinynv_exec_module_t *, const tinynv_kernel_desc_t *, const uint32_t[3],
                            const uint32_t[3], uint32_t, const void *, size_t);
  PROF_START(ex);
  int rc = tinynv_exec_run_inner(ex, m, k, grid, block, dyn_smem, params, params_len);
  PROF_END(ex, PROF_LAUNCH);
  return rc;
}

int tinynv_exec_run_inner(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k,
                          const uint32_t grid[3], const uint32_t block[3], uint32_t dyn_smem, const void *params,
                          size_t params_len) {


  uint64_t stack = (uint64_t)k->min_stack + 0x240;
  if (stack > TINYNV_SLM_MAX_PER_THREAD)
    return tinynv_fail("kernel %s needs %llu bytes of stack a thread; the most a thread can have is %u", k->name,
                       (unsigned long long)stack, (unsigned)TINYNV_SLM_MAX_PER_THREAD);
  if (tinynv_exec_ensure_local_memory(ex, (uint32_t)stack)) return -1;

  if (params_len > TINYNV_CBUF0_MAX || k->param_base > TINYNV_CBUF0_MAX - params_len)
    return tinynv_fail("kernel %s: %zu bytes of parameters at %#x do not fit constant bank 0 (%u bytes)", k->name,
                       params_len, k->param_base, (unsigned)TINYNV_CBUF0_MAX);


  uint32_t cbuf0_bytes = (uint32_t)(k->param_base + params_len);
  if (cbuf0_bytes < TINYNV_QMD_CBUF0_MIN_DWORDS * 4) cbuf0_bytes = TINYNV_QMD_CBUF0_MIN_DWORDS * 4;
  cbuf0_bytes = (cbuf0_bytes + 0xff) & ~0xffu;
  uint64_t slot = TINYNV_QMD_SLOT_BYTES;
  if (ex->rec) return rec_launch(ex, m, k, grid, block, dyn_smem, params, params_len, cbuf0_bytes);


  unsigned cap = (ex->hybrid_delivery && ex->after_stall) ? ex->short_chain : (unsigned)ex->chain_max;
  if (ex->nchain >= (int)cap && tinynv_exec_flush(ex)) return -1;


  if (ex->delta_rewind && ex->after_stall && !ex->nchain && ex->region[AR_DESC].next) {
    ex->region[AR_DESC].next = ex->region[AR_DESC].size;
    ex->delta_rewind_n++;
  }


  int kboundary = ex->kprof_on && ex->kboundary_pending;
  if (kboundary) {
    ex->kboundary_pending = 0;
    if (ex->kharvest != ex->kwrite) exi_kprof_harvest(ex, exi_sem_read_slot(ex, 0), 2);
    if (ex->kharvest == ex->kwrite) ex->kwrite = ex->kharvest = 0;
  }
  if (!exi_arena_fits(ex, AR_DESC, slot + cbuf0_bytes, 256) && tinynv_exec_flush(ex)) return -1;

  uint64_t qmd_va;
  uint8_t *host = exi_arena(ex, AR_DESC, slot + cbuf0_bytes, 256, &qmd_va);
  if (!host) return -1;

  tinynv_qmd_t q;
  if (build_qmd(ex, m, k, grid, block, dyn_smem, cbuf0_bytes, qmd_va, slot, &q)) return -1;


  uint64_t at = ex->reserved + 1;
  if (at > 0xffffffffull) return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at);


  if (!ex->tail_release && !ex->no_chain_deps &&
      tinynv_qmd_release(&q, ex->sem.va + SEM_SLOT(0), at, ex->profile) < 0)
    return tinynv_fail("the descriptor has no free release slot");


  uint32_t kslot_i = TINYNV_KPROF_SLOTS;
  if (ex->kprof_on) {
    uint32_t next = (ex->kwrite + 1) % TINYNV_KPROF_SLOTS;
    if (next == ex->kharvest) exi_kprof_harvest(ex, exi_sem_read_slot(ex, 0), 0);
    if (next == ex->kharvest) { ex->klost++; ex->kgap_break = 1; }
    else {
      kslot_i = ex->kwrite;
      tinynv_kprof_slot_t *s = &ex->kslot[kslot_i];
      s->at = at;
      s->row = exi_kprof_row(ex, k);
      s->first = ex->nchain == 0;
      s->boundary = (uint8_t)kboundary;
      s->tail = 0;
      s->broken = (uint8_t)ex->kgap_break;
      ex->kgap_break = 0;
      if (tinynv_qmd_release(&q, ex->kring.va + 16ull * kslot_i, at, 1) < 0)
        return tinynv_fail("the descriptor has no free release slot for its stamp");
      ex->kwrite = next;
    }
  }


  if (!ex->no_chain_deps && ex->nchain &&
      tinynv_qmd_chain(&ex->chain[ex->nchain - 1].qmd, qmd_va, ex->chain_prefetch)) return -1;

  memset(host + TINYNV_QMD_BYTES, 0, slot - TINYNV_QMD_BYTES);
  tinynv_qmd_cbuf0((uint32_t *)(host + slot), cbuf0_bytes / 4, q.v3, TINYNV_SHARED_WINDOW, TINYNV_LOCAL_WINDOW, grid, block);
  if (params_len) memcpy(host + slot + k->param_base, params, params_len);


  ex->chain[ex->nchain].qmd = q;
  ex->chain[ex->nchain].host = host;
  ex->chain[ex->nchain].va = qmd_va;
  ex->chain[ex->nchain].len = (uint32_t)(slot + cbuf0_bytes);
  ex->chain[ex->nchain].kslot = kslot_i;
  ex->nchain++;
  if (!ex->internal_work) ex->launches_since_ka++;


  if (ex->ring_async && ex->nchain == 16 && ex->g->ring_pending) {
    PROF_START(ex);
    int rc = exi_ring_complete(ex);
    PROF_END(ex, PROF_RING);
    if (rc) return -1;
  }
  ex->reserved = at;
  tinynv_exec_order_launch(ex, at);


  return ex->sync ? tinynv_exec_flush(ex) : 0;
}


int tinynv_exec_tail_release(const char *e) { return !e || !*e || *e != '0'; }
