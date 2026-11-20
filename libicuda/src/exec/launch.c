// Module D: split from exec.c (ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c) with no change of behaviour.
// Audit: docs/audit/D-execution.md. This part: launches: build_qmd, rec_launch, run_inner, local memory, module load and unload.
#include "exec_internal.h"


int tinynv_exec_launch(tinynv_exec_t *ex, uint64_t qmd_va) {
  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va)) return -1;
  // the caches have to forget what the last kernel left in them, or this one reads its predecessor's constants
  if (tinynv_cmd_memory_barrier(&c)) return -1;
  if (tinynv_cmd_launch(&c, qmd_va)) return -1;
  return exi_run(ex, &ex->g->gsp.compute_q, &c, va);
}

// Local memory is a property of the die, not of a kernel: every thread that could be resident at once needs its own, so
// it is sized for the whole chip and only grown when a kernel wants more per thread than the last one did.
//
// D-H7: nothing is committed until the engine has been handed the new range. The size is rounded in 64 bits and bounded
// (a per-thread ask near 2^32 rounded in 32 bits to a small one); a failed allocation leaves the size as it was, so the
// next launch asks again; and the old range is freed only after the batch pointing the engine at the new one went out.
// If that batch fails, where the engine's local memory now points is unknown: both ranges are leaked and the exec is
// poisoned.
int tinynv_exec_ensure_local_memory(tinynv_exec_t *ex, uint32_t per_thread) {
  if (exi_refuse(ex)) return -1;   // D-H5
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
  // the old range is about to stop being mapped, and a kernel already submitted is still using it as its stack
  if (tinynv_exec_idle(ex)) { tinynv_vmap_free(&ex->g->mm, &slm); return -1; }   // nothing was told of the new one

  uint64_t va;
  tinynv_cmdbuf_t c;
  if (exi_batch_begin(ex, &ex->g->gsp.compute_q, 40, &c, &va) || tinynv_cmd_local_memory(&c, slm.va, per_tpc) ||
      exi_run(ex, &ex->g->gsp.compute_q, &c, va))
    return exi_poison(ex, "the engine could not be moved to new local memory (%s); where it points is unknown, so both "
                          "ranges are leaked", tinynv_last_error());
  tinynv_vmap_t old = ex->slm;
  ex->slm = slm;
  ex->slm_per_thread = (uint32_t)want;
  tinynv_vmap_free(&ex->g->mm, &old);   // idle above: nothing submitted before the switch still uses it
  return 0;
}

// Putting a cubin where the GPU can run it: lay the sections out into one block, fix up the addresses inside it now
// that the block has one, and copy it across. The guard page after it is not decoration - the instruction prefetcher
// reads past the end of a kernel and faults on memory that is not mapped.
#define IMAGE_GUARD 0x1000

int tinynv_exec_load(tinynv_exec_t *ex, const tinynv_cubin_t *cb, const char *kernel, tinynv_exec_module_t *out) {
  if (exi_refuse(ex)) return -1;   // D-H5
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
      // the tail, including the guard page: the prefetcher reads past the end of a kernel, and what it finds should be
      // zeros this driver put there rather than whatever the last tenant of that memory left
      tinynv_exec_zero(ex, out->mem.va + out->layout.len, bytes - out->layout.len)) {
    // D-H8: the upload may be held for the next batch or in flight, and either lands in this image: drained before it
    // is unmapped. A drain that fails (a poisoned exec refuses to drain) leaks the image and poisons the exec.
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
  // WHERE EACH IMAGE LANDS (B, 2026-09-24; C8 191356): the SM-error report names a warp pc and nothing said which module
  // held it. Print-only, once per module at its FIRST LAUNCH (this load runs inside kernel_ready_locked): the image's VA
  // range, the kernel whose launch loaded it, and FNV-1a 64 over the cubin bytes as received - the same hash the guest
  // shim prints under TINYCU_IMAGE_HASH=1 (shim.c:2792), so tools/b-slot/pc_map.py joins a pc to its guest library.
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
  // no idle here: the caller owns the ordering, because it is the one that knows no kernel from this module is queued
  tinynv_vmap_free(mm, &m->mem);
  tinynv_image_free(&m->layout);
  memset(m, 0, sizeof(*m));
}

// test_hw_namedbar's must-fail arm: nonzero overrides every launch's BARRIER_COUNT (1 reproduces the pre-fix grant)
uint32_t tinynv_exec_test_barriers_force;
// The whole of a launch as the caller sees it, timed as one thing. Everything else the summary reports is subtracted
// from this, so if the parts do not add up the difference is real work nobody has named yet rather than a rounding.
// One descriptor, as this driver builds them: the kernel's own numbers, the constant banks, the tail the measurement
// knobs asked for. Shared by the ordinary launch and the recorder, so a recorded token's descriptors are exactly the
// ones a plain launch would have built at that address.
static int build_qmd(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k, const uint32_t grid[3],
                     const uint32_t block[3], uint32_t dyn_smem, uint32_t cbuf0_bytes, uint64_t qmd_va, uint64_t slot,
                     tinynv_qmd_t *out) {
  tinynv_gsp_t *gsp = &ex->g->gsp;
  tinynv_qmd_t q;
  memset(&q, 0, sizeof(q));
  // D-M3: summed in 64 bits; a dynamic size near 2^32 wrapped to a small grant the ceiling below then passed
  uint64_t shmem = ((uint64_t)0x400 + k->static_smem + dyn_smem + 127) & ~127ull;
  if (shmem > TINYNV_SMEM_MAX_CARVEOUT)
    return tinynv_fail("kernel %s wants %llu bytes of shared memory (%u static, %u dynamic); no carveout is that large",
                       k->name, (unsigned long long)shmem, k->static_smem, dyn_smem);
  // Which descriptor generation this chip takes, by the same test the oracle makes: the compute class it answers to.
  // Ampere and Ada take v3, Blackwell v5. memset left this at v5, which is right for exactly one of the three.
  q.v3 = ex->g->dev.class_compute < TINYNV_CLASS_COMPUTE_BLACKWELL_A;
  tinynv_qmd_program_t prog = {.regs = k->regs,
                               // What the kernel declared plus what the caller asked for at the call site. The descriptor
                               // holds one number, so the two have to be added here: a kernel given only its static
                               // share does not fail, it indexes past the end of what it was given.
                               .shmem = (uint32_t)shmem,
                               .slm_per_thread = ex->slm_per_thread,
                               .prog_size = (uint32_t)k->text_size,
                               .sass_version = tinynv_sass_version(gsp->sm_version),
                               .barriers = tinynv_exec_test_barriers_force ? tinynv_exec_test_barriers_force : k->num_barriers};
  // the field is 5 bits (nv_regs.h BARRIER_COUNT 1137-1141): a kernel declaring more is refused by name, never truncated
  if (prog.barriers > 31) return tinynv_fail("kernel %s declares %u barriers; the descriptor holds at most 31", k->name, prog.barriers);
  tinynv_qmd_launch_t l = {.program_addr = m->mem.va + m->layout.text_off};
  for (int i = 0; i < 3; i++) { l.grid[i] = grid[i]; l.block[i] = block[i]; }

  // Bank 0 is the one being built here, in this allocation; the rest are sections of the image, and a kernel that reads
  // a __device__ table finds its address in one of them.
  prog.constbuf_used[0] = 1;
  // The tail of every descriptor: the oracle's unless a measurement mode asked otherwise. With per-launch releases
  // (TINYNV_TAIL_RELEASE=0) every descriptor releases and keeps the system-scope barrier, so the membar knob only
  // reaches the non-releasing links of a tail-released chain; the flush puts the tail back to system scope.
  prog.membar = ex->tail_release ? ex->qmd_membar : TINYNV_QMD_MEMBAR_SYS;
  prog.invalidate = ex->qmd_invalidate;
  // The size bound is the cubin's section, not the allocation: nvcc sizes .nv.constant0 to exactly the driver's
  // parameters plus the kernel's, so it always covers the arguments written below, and the allocation is only larger
  // because constant buffers are placed on 256 byte boundaries. Binding the allocation's size instead would tell the
  // hardware a buffer is bigger than the compiler said it was.
  // D-M4: and never past the slot: a section larger than what this launch allocated would let the kernel read the next
  // launch's parameters, so the bound is the smaller of the two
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

// TINYNV_GRAPH_RESIDENT: a launch while a token is being recorded goes into the recording's own region - the same
// descriptor, at an address the engine will read on every replay - and is linked to the one before it. Nothing is
// reserved on the timeline and nothing is handed over: the whole token becomes one chain, sealed and run by
// tinynv_exec_graph_end, and run again by tinynv_exec_graph_launch.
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
    // this chain is full: it ends at the previous descriptor and the next one starts here
    ch->tail_va = r->used ? (uint64_t)(r->prev_host - (uint8_t *)r->mirror.dma.va) + r->mem.va : 0;
    ch->tail_qmd = r->prev_qmd;
    ch = NULL;
  }
  if (ch) {
    // the previous descriptor schedules this one; its bytes are written again with the link in them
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
  if (exi_refuse(ex)) return -1;   // D-H5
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

  // A kernel's stack, plus what the driver reserves below it. This is per thread; the die multiplies it out.
  // D-H7: the stack plus the ABI's reserve, added in 64 bits (min_stack near 2^32 wrapped to a small ask)
  uint64_t stack = (uint64_t)k->min_stack + 0x240;
  if (stack > TINYNV_SLM_MAX_PER_THREAD)
    return tinynv_fail("kernel %s needs %llu bytes of stack a thread; the most a thread can have is %u", k->name,
                       (unsigned long long)stack, (unsigned)TINYNV_SLM_MAX_PER_THREAD);
  if (tinynv_exec_ensure_local_memory(ex, (uint32_t)stack)) return -1;
  // D-M4: constant bank 0 is 64 KB; parameters past it are refused before any size is narrowed to 32 bits
  if (params_len > TINYNV_CBUF0_MAX || k->param_base > TINYNV_CBUF0_MAX - params_len)
    return tinynv_fail("kernel %s: %zu bytes of parameters at %#x do not fit constant bank 0 (%u bytes)", k->name,
                       params_len, k->param_base, (unsigned)TINYNV_CBUF0_MAX);

  // The descriptor and constant buffer 0 share one allocation, the way the oracle lays it out: the descriptor in the
  // first slot and the buffer right after it, with the driver's parameters first and the kernel's at the offset the
  // cubin names. On Blackwell that offset is 0x380, which is exactly the 224 dwords of driver parameters, so the two
  // meet with no gap - a property of this architecture rather than a rule, since sm_86 puts it at 0x160 and the driver
  // parameters somewhere else entirely. Nothing here should be carried to another architecture without checking that.
  uint32_t cbuf0_bytes = (uint32_t)(k->param_base + params_len);
  if (cbuf0_bytes < TINYNV_QMD_CBUF0_MIN_DWORDS * 4) cbuf0_bytes = TINYNV_QMD_CBUF0_MIN_DWORDS * 4;
  cbuf0_bytes = (cbuf0_bytes + 0xff) & ~0xffu;                 // constant buffers start and end 256 aligned
  uint64_t slot = TINYNV_QMD_SLOT_BYTES;
  if (ex->rec) return rec_launch(ex, m, k, grid, block, dyn_smem, params, params_len, cbuf0_bytes);

  // Two reasons to hand the chain over before building into it: it is full, or the arena has no room left and is about
  // to start again from the bottom, which would give these descriptors' bytes to something else. Both are checked here
  // rather than inside the allocator, which cannot flush without re-entering itself.
  // The first chain after the engine has stood still is deliberately short, so its descriptors fit in a pushbuffer
  // and the batch that restarts the engine needs no copy engine. Every chain after it is full depth; the cost is one
  // chain's overhead (~22 us) once a token, and what it buys is the delivery handoff moving off the critical path.
  unsigned cap = (ex->hybrid_delivery && ex->after_stall) ? ex->short_chain : (unsigned)ex->chain_max;
  if (ex->nchain >= (int)cap && tinynv_exec_flush(ex)) return -1;
  // TINYNV_DELTA_REWIND: come round now, at the first launch after a standstill, rather than wherever the region
  // happens to run out. Measured 2026-09-19 with sub-launch runs engaging on every flush: each launch's span still
  // differed from what was last delivered at its address by ~35% (70 KB of a 200 KB flush, dword-precise), and the
  // pushbuffer that carried it cost the MoE decode 44% - because the ring rewinds at a chain boundary, not a token
  // boundary, so the launch last delivered at an address is a DIFFERENT launch of the same kernel from another
  // layer or another point in the token, and the diff is between two layers' pointers and strides rather than
  // between one launch and its own previous-token self. Starting each token from the bottom makes launch k of every
  // token land where launch k of the last one did. Then what differs is what actually changes a token: a release
  // value, a KV position, an offset - a few dwords a launch.
  //
  // Done by declaring the region full so the next placement comes round through arena()'s own wrap path, which is
  // the only path that knows how: it refuses if a chain is pending (none is - the standstill flushed it), pushes and
  // flushes, waits per piece for whatever still owns the bytes, and refuses if any span is unaccounted for. Nothing
  // here reasons about ownership; that is deliberate. The region has to hold a whole token between rewinds (a dense
  // 27B decode token is ~2.5 MB of descriptors, the region 64 MB); a token that does not fit simply wraps as before.
  if (ex->delta_rewind && ex->after_stall && !ex->nchain && ex->region[AR_DESC].next) {
    ex->region[AR_DESC].next = ex->region[AR_DESC].size;
    ex->delta_rewind_n++;
  }
  // TINYNV_KERNEL_PROFILE: the ring comes round where the descriptors do - at the first launch after a standstill -
  // once everything given out has been read, so launch k of every token stamps the same slot and the release address
  // in its descriptor is the same bytes token to token for the delta path. This launch is also the token boundary:
  // the interval ending at its stamp holds the engine's idle time and the host's turnaround, and is kept apart.
  // The wait that ended the standstill left the last chain's tail unread (its stamp follows the timeline release);
  // by now the host has been away sampling a token, so it is read here, and if a stamp has not landed after all the
  // payload check counts it missing rather than believing it.
  int kboundary = ex->kprof_on && ex->kboundary_pending;
  if (kboundary) {
    ex->kboundary_pending = 0;
    if (ex->kharvest != ex->kwrite) exi_kprof_harvest(ex, exi_sem_read_slot(ex, 0), 2);
    if (ex->kharvest == ex->kwrite) ex->kwrite = ex->kharvest = 0;
  }
  if (!exi_arena_fits(ex, AR_DESC, slot + cbuf0_bytes, 256) && tinynv_exec_flush(ex)) return -1;

  uint64_t qmd_va;
  uint8_t *host = exi_arena(ex, AR_DESC, slot + cbuf0_bytes, 256, &qmd_va);  // the launch method carries the address shifted by eight
  if (!host) return -1;

  tinynv_qmd_t q;
  if (build_qmd(ex, m, k, grid, block, dyn_smem, cbuf0_bytes, qmd_va, slot, &q)) return -1;

  // The kernel reports its own completion rather than the command stream reporting it. That is what removes the
  // wait-for-idle between launches: a release in the command stream has to wait for the engine to go quiet before it
  // can be trusted, and waiting for the engine to go quiet is exactly what stops this kernel overlapping the next.
  uint64_t at = ex->reserved + 1;
  if (at > 0xffffffffull) return tinynv_fail("the timeline has run past 32 bits (%llu batches)", (unsigned long long)at);
  // Under TINYNV_TAIL_RELEASE the release is attached at the flush instead, to the last descriptor only. The value is
  // still reserved here, so nothing about how work is numbered changes - only how much of that numbering the engine is
  // asked to report. What is being measured is whether that report is what a launch costs.
  // Until 2026-09-19 THIS was the release the default configuration used, and the one the profile had to stamp:
  // TINYNV_TAIL_RELEASE was off unless asked for, so the flush-time release in tinynv_exec_flush - which I stamped
  // first, and then stamped again a different way - was not executed on any ordinary run. Both of those "fixes"
  // changed code that did not run, which is why the number they were meant to fix did not move either time. The
  // default has since flipped (tinynv_exec_tail_release says why), so the flush-time release is now the ordinary one
  // and this branch is the TINYNV_TAIL_RELEASE=0 diagnostic; both are stamped under the profile, and test_exec_mode
  // pins which one an empty environment takes. Every descriptor releasing a four word report is not a cost: they
  // retire in order and each overwrites the last, so +8 ends up holding the clock of whichever kernel finished most
  // recently. Which is the definition of the thing being measured.
  if (!ex->tail_release && !ex->no_chain_deps &&
      tinynv_qmd_release(&q, ex->sem.va + SEM_SLOT(0), at, ex->profile) < 0)
    return tinynv_fail("the descriptor has no free release slot");
  // TINYNV_KERNEL_PROFILE: this descriptor's own report - its value, then the engine's clock - into the next ring
  // slot. Whether it turns out to be the chain's tail is decided at the flush, which then takes this off and stamps
  // the tail from the command stream. A full ring first reads what has retired; if it is still full the launch goes
  // unstamped and the next stamped interval is marked as spanning two kernels rather than counted.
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

  // Ordering. Nothing in the command stream separates one kernel from the next any more, so the order has to be in the
  // descriptors: the one before this points at it and schedules it when it finishes. Without this a launch and the
  // launch after it are both resident at once, which is right for independent kernels and silently wrong for the ones
  // that read what their predecessor wrote - which is almost all of them.
  if (!ex->no_chain_deps && ex->nchain &&
      tinynv_qmd_chain(&ex->chain[ex->nchain - 1].qmd, qmd_va, ex->chain_prefetch)) return -1;

  memset(host + TINYNV_QMD_BYTES, 0, slot - TINYNV_QMD_BYTES);
  tinynv_qmd_cbuf0((uint32_t *)(host + slot), cbuf0_bytes / 4, q.v3, TINYNV_SHARED_WINDOW, TINYNV_LOCAL_WINDOW, grid, block);
  if (params_len) memcpy(host + slot + k->param_base, params, params_len);

  // Held, not handed over: the next launch still has to be able to write its address into this descriptor. The bytes
  // are copied into the arena by flush(), once no more editing can happen.
  ex->chain[ex->nchain].qmd = q;
  ex->chain[ex->nchain].host = host;
  ex->chain[ex->nchain].va = qmd_va;
  ex->chain[ex->nchain].len = (uint32_t)(slot + cbuf0_bytes);
  ex->chain[ex->nchain].kslot = kslot_i;
  ex->nchain++;
  if (!ex->internal_work) ex->launches_since_ka++;
  // TINYNV_RING_ASYNC: the previous chain's announcement is completed here, sixteen launches in, by which time its
  // fence read's reply has arrived; the doorbell is then at most ~30 us later than a blocking announcement would
  // have rung it, and the host spent those microseconds building rather than waiting.
  if (ex->ring_async && ex->nchain == 16 && ex->g->ring_pending) {
    PROF_START(ex);
    int rc = tinynv_submit_ring_complete(ex->g);
    PROF_END(ex, PROF_RING);
    if (rc) return -1;
  }
  ex->reserved = at;
  tinynv_exec_order_launch(ex, at);

  // Asking the firmware whether anything faulted happens at the flush, not here. It is two reads across the link every
  // time it is asked - the status queue's read and write pointers - and across a link where a round trip is a
  // microsecond or two, doing that once per launch was a third of the entire per-launch cost to ask a question whose
  // answer almost always is "nothing". Once per chain asks it thirty-two times less often and answers the same
  // question: a kernel that faults on some of its blocks still releases its semaphore, so the only place a fault is
  // ever mentioned is the status queue, and reading it a little later still reads it.
  return ex->sync ? tinynv_exec_flush(ex) : 0;
}

// Chain depth, asked for rather than compiled in. Sweeping it is how the two failures at 32 and at 2 were told apart,
// and doing that by editing a header means every measurement comes from a build whose id says "dirty" - which is
// exactly the provenance you want when a result is surprising, and exactly what you cannot have if the knob is a
// constant. The array is still sized by the compile-time maximum; this only lowers it.
// Taken as an argument rather than read here, for the same reason the submission mode is: the resolved value is what
// a run depends on, and with the environment unset that value is now the ONLY thing carrying the fast path. A default
// nobody can check without a card is a claim that can only be agreed with.
// Where the chain's timeline release is attached: one per descriptor (0, the default) or one on the tail only (1).
//
// A resolver like the others, because being resolved inline is part of how this cost three card runs. Every other mode
// in this file can be asked about without a card - which is what makes "the default is X" a checkable claim instead of
// a line of code somebody has to find. This one was a getenv buried in the middle of exec_init, and I twice
// instrumented the release it selects AWAY from while believing I had instrumented the one that runs.
// On by default since 2026-09-19 (Antonio's word, after the day's measurements): releasing once per chain is what
// leaves a token's descriptors byte-identical to the previous token's except for what actually changed, which is
// what lets TINYNV_DELTA_DELIVERY patch ~2 KB a flush instead of ~7 KB and turned the MoE decode from a loss into a
// gain. TINYNV_TAIL_RELEASE=0 releases per launch again, which is the setting that can locate a stall inside a chain.
int tinynv_exec_tail_release(const char *e) { return !e || !*e || *e != '0'; }
