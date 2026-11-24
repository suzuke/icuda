// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/submit.c.


#include "submit.h"
#include "gpu.h"
#include "tinynv_internal.h"
#include "nv_regs.h"
#include <stdio.h>
#include <string.h>

#define NV_METHOD(subc, mthd, n) ((2u << 28) | ((uint32_t)(n) << 16) | ((uint32_t)(subc) << 13) | ((uint32_t)(mthd) >> 2))


#define NV_METHOD_NI(subc, mthd, n) ((6u << 28) | ((uint32_t)(n) << 16) | ((uint32_t)(subc) << 13) | ((uint32_t)(mthd) >> 2))
#define NV_FLAG(field, value) ((uint32_t)(value) << field##_LO)

static int push(tinynv_cmdbuf_t *c, uint32_t w) {
  if (c->n >= c->cap) return tinynv_fail("the command buffer holds %u dwords and the batch needs more", c->cap);
  c->words[c->n++] = w;
  return 0;
}

int tinynv_cmd_method(tinynv_cmdbuf_t *c, uint32_t subc, uint32_t mthd, const uint32_t *vals, uint32_t n) {
  if (push(c, NV_METHOD(subc, mthd, n))) return -1;
  for (uint32_t i = 0; i < n; i++) if (push(c, vals[i])) return -1;
  return 0;
}


static int method_ni(tinynv_cmdbuf_t *c, uint32_t subc, uint32_t mthd, const uint32_t *vals, uint32_t n) {
  if (push(c, NV_METHOD_NI(subc, mthd, n))) return -1;
  for (uint32_t i = 0; i < n; i++) if (push(c, vals[i])) return -1;
  return 0;
}


int tinynv_cmd_inline_upload(tinynv_cmdbuf_t *c, uint64_t dst, const void *src, uint32_t n) {
  if (!n || (n & 3u)) return tinynv_fail("an inline upload is a whole number of dwords, not %u bytes", n);
  if (dst & 3u) return tinynv_fail("an inline upload writes dwords, so %#llx must be 4-byte aligned",
                                   (unsigned long long)dst);
  uint32_t set[4] = {n, 1, (uint32_t)(dst >> 32), (uint32_t)dst};
  if (tinynv_cmd_method(c, 1, NVC6C0_LINE_LENGTH_IN, set, 4)) return -1;


  uint32_t go = NV_FLAG(NVC6C0_LAUNCH_DMA_DST_MEMORY_LAYOUT, NVC6C0_LAUNCH_DMA_DST_MEMORY_LAYOUT_PITCH) |
                NV_FLAG(NVC6C0_LAUNCH_DMA_COMPLETION_TYPE, NVC6C0_LAUNCH_DMA_COMPLETION_TYPE_FLUSH_ONLY) |
                NV_FLAG(NVC6C0_LAUNCH_DMA_REDUCTION_ENABLE, NVC6C0_LAUNCH_DMA_REDUCTION_ENABLE_FALSE) |
                NV_FLAG(NVC6C0_LAUNCH_DMA_SYSMEMBAR_DISABLE, NVC6C0_LAUNCH_DMA_SYSMEMBAR_DISABLE_FALSE);
  if (tinynv_cmd_method(c, 1, NVC6C0_LAUNCH_DMA, &go, 1)) return -1;
  uint32_t words[TINYNV_INLINE_MAX / 4];
  if (n > TINYNV_INLINE_MAX) return tinynv_fail("%u bytes is past what this driver will put in a pushbuffer", n);
  memcpy(words, src, n);
  return method_ni(c, 1, NVC6C0_LOAD_INLINE_DATA, words, n / 4);
}


static int semaphore(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value, uint32_t flags) {
  uint32_t v[5] = {(uint32_t)addr, (uint32_t)(addr >> 32), (uint32_t)value, (uint32_t)(value >> 32), flags};
  return tinynv_cmd_method(c, 0, NVC56F_SEM_ADDR_LO, v, 5);
}

int tinynv_cmd_wait(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {

  return semaphore(c, addr, value, NV_FLAG(NVC56F_SEM_EXECUTE_PAYLOAD_SIZE, NVC56F_SEM_EXECUTE_PAYLOAD_SIZE_64BIT) |
                                   NV_FLAG(NVC56F_SEM_EXECUTE_OPERATION, NVC56F_SEM_EXECUTE_OPERATION_ACQ_CIRC_GEQ));
}


int tinynv_cmd_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {
  return semaphore(c, addr, value, NV_FLAG(NVC56F_SEM_EXECUTE_PAYLOAD_SIZE, NVC56F_SEM_EXECUTE_PAYLOAD_SIZE_64BIT) |
                                   NV_FLAG(NVC56F_SEM_EXECUTE_OPERATION, NVC56F_SEM_EXECUTE_OPERATION_RELEASE) |
                                   NV_FLAG(NVC56F_SEM_EXECUTE_RELEASE_TIMESTAMP,
                                           NVC56F_SEM_EXECUTE_RELEASE_TIMESTAMP_EN));
}

int tinynv_cmd_release_ts(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value, int timestamp) {


  if (semaphore(c, addr, value, NV_FLAG(NVC56F_SEM_EXECUTE_PAYLOAD_SIZE, NVC56F_SEM_EXECUTE_PAYLOAD_SIZE_64BIT) |
                                NV_FLAG(NVC56F_SEM_EXECUTE_OPERATION, NVC56F_SEM_EXECUTE_OPERATION_RELEASE) |
                                NV_FLAG(NVC56F_SEM_EXECUTE_RELEASE_WFI, NVC56F_SEM_EXECUTE_RELEASE_WFI_EN) |
                                NV_FLAG(NVC56F_SEM_EXECUTE_RELEASE_TIMESTAMP,
                                        timestamp ? NVC56F_SEM_EXECUTE_RELEASE_TIMESTAMP_EN
                                                  : NVC56F_SEM_EXECUTE_RELEASE_TIMESTAMP_DIS)))
    return -1;


  if (timestamp) return 0;
  uint32_t zero = 0;
  return tinynv_cmd_method(c, 0, NVC56F_NON_STALL_INTERRUPT, &zero, 1);
}

int tinynv_cmd_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {
  return tinynv_cmd_release_ts(c, addr, value, 0);
}


int tinynv_cmd_release_clocked(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {
  if (tinynv_cmd_release_ts(c, addr, value, 1)) return -1;
  uint32_t zero = 0;
  return tinynv_cmd_method(c, 0, NVC56F_NON_STALL_INTERRUPT, &zero, 1);
}


int tinynv_cmd_copy_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {
  uint32_t v[3] = {(uint32_t)(addr >> 32), (uint32_t)addr, (uint32_t)value};
  if (tinynv_cmd_method(c, 4, NVC6B5_SET_SEMAPHORE_A, v, 3)) return -1;
  uint32_t go = NV_FLAG(NVC6B5_LAUNCH_DMA_FLUSH_ENABLE, NVC6B5_LAUNCH_DMA_FLUSH_ENABLE_TRUE) |
                NV_FLAG(NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE, NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_FOUR_WORD_SEMAPHORE);
  return tinynv_cmd_method(c, 4, NVC6B5_LAUNCH_DMA, &go, 1);
}

int tinynv_cmd_copy_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) {
  uint32_t v[3] = {(uint32_t)(addr >> 32), (uint32_t)addr, (uint32_t)value};
  if (tinynv_cmd_method(c, 4, NVC6B5_SET_SEMAPHORE_A, v, 3)) return -1;
  uint32_t go = NV_FLAG(NVC6B5_LAUNCH_DMA_FLUSH_ENABLE, NVC6B5_LAUNCH_DMA_FLUSH_ENABLE_TRUE) |
                NV_FLAG(NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE, NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE);
  return tinynv_cmd_method(c, 4, NVC6B5_LAUNCH_DMA, &go, 1);
}


uint64_t tinynv_local_memory_size(const tinynv_die_t *die, uint32_t slm_per_thread, uint64_t *bytes_per_tpc) {
  uint64_t per_warp = ((uint64_t)slm_per_thread * 32 + 0x1ff) & ~0x1ffull;
  uint64_t tpc = (per_warp * die->max_warps_per_sm * die->num_sm_per_tpc + 0x7fff) & ~0x7fffull;
  if (bytes_per_tpc) *bytes_per_tpc = tpc;
  return (tpc * die->num_tpc_per_gpc * die->num_gpcs + 0x1ffff) & ~0x1ffffull;
}


int tinynv_cmd_local_memory(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t bytes_per_tpc) {
  uint32_t at[2] = {(uint32_t)(addr >> 32), (uint32_t)addr};
  if (tinynv_cmd_method(c, 1, NVC6C0_SET_SHADER_LOCAL_MEMORY_A, at, 2)) return -1;

  uint32_t sz[3] = {(uint32_t)(bytes_per_tpc >> 32), (uint32_t)bytes_per_tpc, 0xff};
  return tinynv_cmd_method(c, 1, NVC6C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A, sz, 3);
}


int tinynv_cmd_memory_barrier(tinynv_cmdbuf_t *c) {
  uint32_t f = NV_FLAG(NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_INSTRUCTION, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_INSTRUCTION_TRUE) |
               NV_FLAG(NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_GLOBAL_DATA, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_GLOBAL_DATA_TRUE) |
               NV_FLAG(NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_CONSTANT, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI_CONSTANT_TRUE);
  return tinynv_cmd_method(c, 1, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI, &f, 1);
}


int tinynv_cmd_set_object(tinynv_cmdbuf_t *c, uint32_t subc, uint32_t cls) {
  return tinynv_cmd_method(c, subc, NVC6C0_SET_OBJECT, &cls, 1);
}


int tinynv_cmd_shader_window(tinynv_cmdbuf_t *c, int shared, uint64_t window) {
  uint32_t v[2] = {(uint32_t)(window >> 32), (uint32_t)window};
  return tinynv_cmd_method(c, 1, shared ? NVC6C0_SET_SHADER_SHARED_MEMORY_WINDOW_A : NVC6C0_SET_SHADER_LOCAL_MEMORY_WINDOW_A,
                           v, 2);
}


int tinynv_cmd_compute_setup(tinynv_cmdbuf_t *c, uint64_t sem_addr, uint64_t sem_value, uint32_t compute_class,
                             uint64_t local_window, uint64_t shared_window) {
  if (tinynv_cmd_wait(c, sem_addr, sem_value)) return -1;
  if (tinynv_cmd_set_object(c, 1, compute_class)) return -1;
  if (tinynv_cmd_shader_window(c, 0, local_window)) return -1;
  if (tinynv_cmd_shader_window(c, 1, shared_window)) return -1;
  return tinynv_cmd_release(c, sem_addr, sem_value + 1);
}

int tinynv_cmd_copy_setup(tinynv_cmdbuf_t *c, uint64_t sem_addr, uint64_t sem_value, uint32_t copy_class) {
  if (tinynv_cmd_wait(c, sem_addr, sem_value)) return -1;
  if (tinynv_cmd_set_object(c, 4, copy_class)) return -1;
  return tinynv_cmd_release(c, sem_addr, sem_value + 1);
}


int tinynv_cmd_copy(tinynv_cmdbuf_t *c, uint64_t dst, uint64_t src, uint64_t bytes) {


  const uint64_t step = 1ull << 31;
  for (uint64_t off = 0; off < bytes; off += step) {
    uint64_t s = src + off, d = dst + off;
    uint32_t ends[4] = {(uint32_t)(s >> 32), (uint32_t)s, (uint32_t)(d >> 32), (uint32_t)d};
    if (tinynv_cmd_method(c, 4, NVC6B5_OFFSET_IN_UPPER, ends, 4)) return -1;
    uint32_t len = (uint32_t)(bytes - off < step ? bytes - off : step);
    if (tinynv_cmd_method(c, 4, NVC6B5_LINE_LENGTH_IN, &len, 1)) return -1;
    uint32_t go = NV_FLAG(NVC6B5_LAUNCH_DMA_DATA_TRANSFER_TYPE, NVC6B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NON_PIPELINED) |
                  NV_FLAG(NVC6B5_LAUNCH_DMA_SRC_MEMORY_LAYOUT, NVC6B5_LAUNCH_DMA_SRC_MEMORY_LAYOUT_PITCH) |
                  NV_FLAG(NVC6B5_LAUNCH_DMA_DST_MEMORY_LAYOUT, NVC6B5_LAUNCH_DMA_DST_MEMORY_LAYOUT_PITCH);
    if (tinynv_cmd_method(c, 4, NVC6B5_LAUNCH_DMA, &go, 1)) return -1;
  }
  return 0;
}


static int dma_semaphore(tinynv_cmdbuf_t *c, uint64_t addr, uint32_t value, uint32_t words) {
  uint32_t v[3] = {(uint32_t)(addr >> 32), (uint32_t)addr, value};
  if (tinynv_cmd_method(c, 4, NVC6B5_SET_SEMAPHORE_A, v, 3)) return -1;
  uint32_t go = NV_FLAG(NVC6B5_LAUNCH_DMA_FLUSH_ENABLE, NVC6B5_LAUNCH_DMA_FLUSH_ENABLE_TRUE) |
                NV_FLAG(NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE, words);
  return tinynv_cmd_method(c, 4, NVC6B5_LAUNCH_DMA, &go, 1);
}

int tinynv_cmd_dma_signal(tinynv_cmdbuf_t *c, uint64_t addr, uint32_t value) {
  return dma_semaphore(c, addr, value, NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE);
}
int tinynv_cmd_dma_timestamp(tinynv_cmdbuf_t *c, uint64_t addr) {
  return dma_semaphore(c, addr, 0, NVC6B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_FOUR_WORD_SEMAPHORE);
}


int tinynv_cmd_launch(tinynv_cmdbuf_t *c, uint64_t qmd_addr) {
  uint32_t addr = (uint32_t)(qmd_addr >> 8);
  if (tinynv_cmd_method(c, 1, NVC6C0_SEND_PCAS_A, &addr, 1)) return -1;
  uint32_t action = NVC6C0_SEND_SIGNALING_PCAS2_B_PCAS_ACTION_PREFETCH_SCHEDULE;
  return tinynv_cmd_method(c, 1, NVC6C0_SEND_SIGNALING_PCAS2_B, &action, 1);
}


uint64_t tinynv_ring_entry(uint64_t cmdbuf_va, uint32_t dwords) {
  return cmdbuf_va | ((uint64_t)dwords << 42) | (1ull << 41);
}


void tinynv_queue_state(tinynv_gpu_t *g, tinynv_queue_t *q, uint32_t *get, uint32_t *put, uint64_t *published) {
  uint64_t base = g->gsp.fifo_mem.ranges[0].paddr;
  *get = q->entries ? nv_rd32(&g->dev.vram, base + q->gpput_off - (TINYNV_GPFIFO_GPPUT_OFF - TINYNV_GPFIFO_GPGET_OFF)) : 0;
  *put = q->entries ? nv_rd32(&g->dev.vram, base + q->gpput_off) : 0;
  *published = q->put;
}


uint64_t tinynv_ring_entry_read(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t slot) {
  if (!q->entries) return 0;
  uint64_t entry = 0;
  nv_rd_block(&g->dev.vram, g->gsp.fifo_mem.ranges[0].paddr + (q->ring_va - g->gsp.fifo_mem.va) + slot * 8, &entry, 8);
  return entry;
}

static int raw_ring_complete(tinynv_gpu_t *g);
static int raw_stage(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {


  if (tinynv_gpu_lost(g)) return tinynv_gpu_lost_fail(g);
  if (!q->entries) return tinynv_fail("this channel has no ring");
  if (g->nstaged == (int)(sizeof g->staged / sizeof g->staged[0]))
    return tinynv_fail("more batches staged than there is room to announce (%d)", g->nstaged);
  uint64_t entry = tinynv_ring_entry(cmdbuf_va, dwords);


  uint64_t base = g->gsp.fifo_mem.ranges[0].paddr;

  uint32_t slot = (uint32_t)(q->put % q->entries);
  uint64_t ring_off = q->ring_va - g->gsp.fifo_mem.va;


  nv_wr_block(&g->dev.vram, base + ring_off + (uint64_t)slot * 8, &entry, 8);
  if (nv_dead(g->dev.pci)) { tinynv_gpu_note_transport(g, "the ring entry's write"); return tinynv_gpu_lost_fail(g); }
  nv_wr32(&g->dev.vram, base + q->gpput_off, (uint32_t)((q->put + 1) % q->entries));
  if (nv_dead(g->dev.pci)) { tinynv_gpu_note_transport(g, "the write pointer's write"); return tinynv_gpu_lost_fail(g); }
  q->put++;
  g->staged[g->nstaged++] = q;
  return 0;
}

static int raw_ring_send(tinynv_gpu_t *g) {
  if (tinynv_gpu_lost(g)) { g->nstaged = 0; return tinynv_gpu_lost_fail(g); }
  if (!g->nstaged) return 0;

  if (g->ring_pending && raw_ring_complete(g)) return -1;
  uint64_t base = g->gsp.fifo_mem.ranges[0].paddr;


  tinynv_queue_t *last = g->staged[g->nstaged - 1];
  g->ring_want = (uint32_t)(last->put % last->entries);

  { int pre = nv_pre(&g->dev.vram);
    g->ring_tok_rc = icd_rd_issue(&g->dev.vram, base + last->gpput_off, 4, &g->ring_tok);
    if (g->ring_tok_rc != ICD_OK) tinynv_io_fail(&g->dev.vram, g->ring_tok_rc, pre, "split read", base + last->gpput_off, 4); }
  for (int i = 0; i < g->nstaged; i++) g->ring_q[i] = g->staged[i];
  g->ring_n = g->nstaged;
  g->nstaged = 0;
  g->ring_pending = 1;
  return 0;
}

static int raw_ring_complete(tinynv_gpu_t *g) {
  if (!g->ring_pending) return tinynv_gpu_lost(g) ? tinynv_gpu_lost_fail(g) : 0;


  uint32_t want = g->ring_want, got = 0xffffffffu;
  if (g->ring_tok_rc == ICD_OK) {
    int pre = nv_pre(&g->dev.vram), rc = icd_rd_take(&g->dev.vram, &g->ring_tok, &got, 4);
    if (rc != ICD_OK) tinynv_io_fail(&g->dev.vram, rc, pre, "split read's take", 0, 4);
  }


  if (got == 0xffffffffu && got != want) tinynv_gpu_lose(g, "the write-pointer read before the doorbell", 0);
  if (got != want && g->submit_checked < 4) {
    g->submit_checked++;


    if (nv_dead(g->dev.pci))
      fprintf(stderr, "tinynv: the write pointer read back as %u where %u was just written - not from the device: the "
              "tinygpu server connection is lost, so this is the transport's failure value and neither this read nor "
              "the doorbells reach the card\n", got, want);
    else if (!tinynv_gpu_lost(g))
      fprintf(stderr, "tinynv: the write pointer read back as %u where %u was just written - the read before the doorbell "
              "is not reaching the device, so it is not ordering anything the engine sees\n", got, want);
  } else if (got == want && !g->submit_checked) {
    g->submit_checked = 1;
    fprintf(stderr, "tinynv: the write pointer reads back as written, so the read before the doorbell reaches the "
            "device\n");
  }
  if (tinynv_gpu_lost(g) || nv_dead(g->dev.pci)) {
    g->ring_n = 0;
    g->ring_pending = 0;
    g->nstaged = 0;
    if (!tinynv_gpu_lost(g)) tinynv_gpu_note_transport(g, "the write-pointer read before the doorbell");
    return tinynv_gpu_lost_fail(g);
  }


  if (got != want) {
    g->ring_n = 0;
    g->ring_pending = 0;
    g->nstaged = 0;
    return tinynv_fail("the write pointer read back as %u where %u was just written, so the read before the doorbell "
                       "orders nothing: the doorbell is not rung and the submission fails", got, want);
  }

  for (int i = 0; i < g->ring_n; i++) {
    int seen = 0;
    for (int j = 0; j < i; j++) if (g->ring_q[j] == g->ring_q[i]) { seen = 1; break; }
    if (!seen) tinynv_wr32(&g->dev, TINYNV_DOORBELL, g->ring_q[i]->token);
  }
  g->ring_n = 0;
  g->ring_pending = 0;

  if (nv_dead(g->dev.pci)) { tinynv_gpu_note_transport(g, "the doorbell"); return tinynv_gpu_lost_fail(g); }
  return 0;
}


static int broken(tinynv_gpu_t *g) {
  return tinynv_fail("the submit path is stopped after an earlier failure (%s): nothing more is staged or rung", g->submit_why);
}
static int breaks(tinynv_gpu_t *g, int rc) {
  if (rc && !g->submit_broken) {
    snprintf(g->submit_why, sizeof g->submit_why, "%s", tinynv_last_error());
    g->submit_broken = 1;
    g->nstaged = 0;


    if (g->ring_pending && g->ring_tok_rc == ICD_OK) {
      uint32_t got;
      (void)icd_rd_take(&g->dev.vram, &g->ring_tok, &got, 4);
      g->ring_tok_rc = ICD_EINVAL;
    }
    g->ring_pending = 0;
    g->ring_n = 0;
  }
  return rc ? -1 : 0;
}
int tinynv_submit_stage(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {
  return g->submit_broken ? broken(g) : breaks(g, raw_stage(g, q, cmdbuf_va, dwords));
}
int tinynv_submit_ring_send(tinynv_gpu_t *g) { return g->submit_broken ? broken(g) : breaks(g, raw_ring_send(g)); }
int tinynv_submit_ring_complete(tinynv_gpu_t *g) { return g->submit_broken ? broken(g) : breaks(g, raw_ring_complete(g)); }

int tinynv_submit_ring(tinynv_gpu_t *g) {
  if (tinynv_submit_ring_send(g)) return -1;
  return tinynv_submit_ring_complete(g);
}

int tinynv_submit(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {
  if (tinynv_submit_stage(g, q, cmdbuf_va, dwords)) return -1;
  return tinynv_submit_ring(g);
}
