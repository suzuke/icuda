// Written for module D: the card-free harness the exec failure tests share (test_exec_poison.c, test_exec_life.c,
// test_exec_threads.c). It is test_upload_order.c's arrangement made reusable: the REAL exec (libicuda/src/exec/*.c)
// runs against recording stand-ins for the command encoders and the submit, with fake_exec_unreachable.c stopping any
// path that would need a card. On top of that, every stand-in can be told to fail, so a test can put a failure exactly
// where the audit says the exec mishandles one:
//   h_fail_cmd       the Nth encoder call from now refuses (1 = the next one), as a full command buffer would
//   h_fail_launch    the next launch method refuses; h_fail_copy the next copy method
//   h_fail_submit    the next staged submit refuses, as a transport write that did not land (D-H3)
//   h_fail_ring      the next ring announcement refuses; h_gsp_fault the next firmware poll reports a fault
//   h_retire         0: a submitted batch's releases land at once (the default); 1: they land only when
//                    h_retire_now() runs, from any thread, as a busy engine would land them later
//   h_enter_want     the next command-buffer piece entered was last used by the batch that releases this value (0:
//                    none), so the arena waits for it there, inside batch_begin, as the real arena.c does once a lap
//   h_place_wrap     the next N command-buffer placements report that the region must come round (wrap=1): one is
//                    a lap (the arena flushes and places again), three run out of room (the space is refused)
// Include it in exactly one translation unit, after defining nothing.
#ifndef EXEC_HARNESS_H
#define EXEC_HARNESS_H
#include "exec.h"
#include "tinynv_internal.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

enum { EV_WAIT, EV_INLINE, EV_LAUNCH, EV_BARRIER, EV_RELEASE, EV_COPY, EV_SUBMIT };
static struct { int kind, batch; uint64_t a, b; } ev[4096];
static int nev, batch;
static uint64_t sem_base;
static pthread_mutex_t h_mu = PTHREAD_MUTEX_INITIALIZER;   // the record is shared when several threads drive the exec
static int h_fail_cmd, h_fail_submit, h_retire, h_fail_launch, h_fail_copy, h_fail_ring, h_gsp_fault;
static uint64_t h_enter_want;
static int h_place_wrap;
static void rec(int kind, uint64_t a, uint64_t b) {
  pthread_mutex_lock(&h_mu);
  if (nev < 4096) { ev[nev].kind = kind; ev[nev].batch = batch; ev[nev].a = a; ev[nev].b = b; nev++; }
  pthread_mutex_unlock(&h_mu);
}
static int take(tinynv_cmdbuf_t *c, uint32_t dwords) {
  if (h_fail_cmd && --h_fail_cmd == 0) return tinynv_fail("test: the encoder refused (h_fail_cmd)");
  if (c->n + dwords > c->cap) return tinynv_fail("the batch was sized for %u dwords and needs %u", c->cap, c->n + dwords);
  c->n += dwords;
  return 0;
}
// the real dword counts (submit.c), as test_upload_order.c has them
int tinynv_cmd_wait(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_WAIT, (addr - sem_base) / 128, value); return take(c, 6); }
int tinynv_cmd_inline_upload(tinynv_cmdbuf_t *c, uint64_t dst, const void *src, uint32_t n) { (void)src; rec(EV_INLINE, dst, n); return take(c, TINYNV_INLINE_DWORDS(n)); }
int tinynv_cmd_launch(tinynv_cmdbuf_t *c, uint64_t qmd_addr) {
  if (h_fail_launch) { h_fail_launch = 0; return tinynv_fail("test: the launch method was refused (h_fail_launch)"); }
  rec(EV_LAUNCH, qmd_addr, 0); return take(c, 4);
}
int tinynv_cmd_memory_barrier(tinynv_cmdbuf_t *c) { rec(EV_BARRIER, 0, 0); return take(c, 2); }
int tinynv_cmd_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_RELEASE, (addr - sem_base) / 128, value); return take(c, 8); }
int tinynv_cmd_release_clocked(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { return tinynv_cmd_release(c, addr, value); }
int tinynv_cmd_copy_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_RELEASE, (addr - sem_base) / 128, value); return take(c, 6); }
int tinynv_cmd_copy(tinynv_cmdbuf_t *c, uint64_t dst, uint64_t src, uint64_t bytes) {
  if (h_fail_copy) { h_fail_copy = 0; return tinynv_fail("test: the copy method was refused (h_fail_copy)"); }
  (void)src; rec(EV_COPY, dst, bytes);
  return take(c, 9u * (uint32_t)((bytes + (1ull << 31) - 1) >> 31));
}
int tinynv_cmd_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { (void)addr; (void)value; return take(c, 6); }
int tinynv_cmd_copy_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { (void)addr; (void)value; return take(c, 6); }

static tinynv_exec_t *cur;
static uint8_t sem_host[4096] __attribute__((aligned(128)));
static struct { uint64_t va, value; } placed[256];
static int nplaced;
// what the engine has been handed and not yet released, per slot (h_retire 1)
static uint64_t h_owed[3];
static void h_land(int slot, uint64_t v) {
  uint64_t o;
  memcpy(&o, sem_host + slot * 128, 8);
  if (v > o) __atomic_store_n((uint64_t *)(void *)(sem_host + slot * 128), v, __ATOMIC_RELEASE);
}
// the engine catches up: everything handed over lands
__attribute__((unused)) static void h_retire_now(void) {
  pthread_mutex_lock(&h_mu);
  for (int s = 0; s < 3; s++) if (h_owed[s]) { h_land(s, h_owed[s]); h_owed[s] = 0; }
  pthread_mutex_unlock(&h_mu);
}
int tinynv_submit(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {
  (void)cmdbuf_va; (void)dwords;
  // as submit.c does (its choke point latches the path broken on any failure; test_submit_fail holds it to that)
  if (h_fail_submit) { h_fail_submit = 0; g->submit_broken = 1; snprintf(g->submit_why, sizeof g->submit_why, "h_fail_submit");
                       return tinynv_fail("test: the submit's transport write did not land (h_fail_submit)"); }
  pthread_mutex_lock(&h_mu);
  for (int i = 0; i < nev; i++) {
    if (ev[i].batch != batch) continue;
    uint64_t v = 0;
    int slot = -1;
    if (ev[i].kind == EV_RELEASE && ev[i].a < 3) { slot = (int)ev[i].a; v = ev[i].b; }
    if (ev[i].kind == EV_LAUNCH) for (int k = 0; k < nplaced; k++) if (placed[k].va == ev[i].a) { slot = 0; v = placed[k].value; }
    // a chain's head names its links (they ride the descriptors): their values are the chain's, the highest is the tail
    if (ev[i].kind == EV_LAUNCH && cur && cur->flush_n > 1 && ev[i].a == cur->chain[0].va)
      for (int k = 0; k < nplaced; k++) for (int l = 1; l < cur->flush_n; l++)
        if (placed[k].va == cur->chain[l].va && placed[k].value > v) { slot = 0; v = placed[k].value; }
    if (slot < 0) continue;
    if (h_retire) { if (v > h_owed[slot]) h_owed[slot] = v; }
    else h_land(slot, v);
  }
  pthread_mutex_unlock(&h_mu);
  rec(EV_SUBMIT, q == &g->gsp.copy_q, 0);
  pthread_mutex_lock(&h_mu); batch++; pthread_mutex_unlock(&h_mu);
  return 0;
}
int tinynv_submit_ring(tinynv_gpu_t *g) {
  if (h_fail_ring) { h_fail_ring = 0; g->submit_broken = 1; snprintf(g->submit_why, sizeof g->submit_why, "h_fail_ring");
                     return tinynv_fail("test: the ring announcement did not land (h_fail_ring)"); }
  return 0;
}
int tinynv_submit_stage(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) { return tinynv_submit(g, q, cmdbuf_va, dwords); }
uint64_t tinynv_arena_place(const tinynv_exec_region_t *rg, uint64_t bytes, uint64_t align, int *wrap) {
  (void)align; *wrap = 0;
  tinynv_exec_region_t *w = (tinynv_exec_region_t *)rg;
  if (h_place_wrap && cur && rg == &cur->region[1]) { h_place_wrap--; *wrap = 1; return 0; }   // region 1: AR_CMD
  uint64_t step = (bytes + 255) & ~255ull;
  if (w->next + step > w->size) w->next = 0;   // the stand-in arena laps without waiting: nothing here reads it back
  uint64_t off = w->next; w->next += step; return off;
}
uint64_t tinynv_arena_enter(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) {
  (void)off; (void)bytes;
  if (!h_enter_want || !cur || rg != &cur->region[1]) return 0;   // region 1: AR_CMD (exec_internal.h)
  uint64_t v = h_enter_want;
  h_enter_want = 0;
  return v;
}
void tinynv_arena_take(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) { (void)rg; (void)off; (void)bytes; }
void tinynv_arena_submitted(tinynv_exec_region_t *rg, uint64_t value) { (void)rg; (void)value; }
void tinynv_arena_mark(tinynv_exec_region_t *rg, uint64_t lo, uint64_t hi, uint64_t value) { (void)rg; (void)lo; (void)hi; (void)value; }
int tinynv_arena_rewind(tinynv_exec_region_t *rg) { (void)rg; return 0; }
int tinynv_qmd_link_check(const tinynv_qmd_t *q, int releases, uint64_t want_payload, uint64_t next_va, const char **why) {
  (void)q; (void)releases; (void)want_payload; (void)next_va; (void)why; return 0;
}
int tinynv_qmd_membar(tinynv_qmd_t *q, int membar) { (void)q; (void)membar; return 0; }
int tinynv_qmd_release_clear(tinynv_qmd_t *q) { (void)q; return 0; }
int tinynv_gsp_poll(tinynv_gpu_t *g) { (void)g; if (h_gsp_fault) { h_gsp_fault = 0; return 1; } return 0; }
void tinynv_note_host_write(const void *dst, size_t n, const char *what) { (void)dst; (void)n; (void)what; }
void tinynv_note_host_region(const void *base, size_t n, const char *what) { (void)base; (void)n; (void)what; }

static void host_view(icd_bar_t *v, void *p, size_t n) {
  static icd_dev_t *d;
  if (!d && icd_open_null(0, &d) != ICD_OK) { fprintf(stderr, "null device: %s\n", icd_last_error()); exit(2); }
  *v = (icd_bar_t){.ptr = p, .base = 0, .size = n, .index = -1, .flags = ICD_WIN_HOST, .dev = d, .ops = NULL};
}

static uint8_t cmd_shadow[1 << 20], stage_buf[1 << 16], qmd_host[TINYNV_EXEC_CHAIN_MAX][TINYNV_QMD_BYTES];
static tinynv_gpu_t *gpu;
// an exec with no card behind it, as test_upload_order.c builds it
static tinynv_exec_t *fresh(void) {
  static tinynv_exec_t ex;
  memset(&ex, 0, sizeof ex);
  if (!gpu) gpu = calloc(1, sizeof *gpu);
  gpu->submit_broken = 0;   // a fresh exec on a gpu whose submit path works
  ex.g = gpu;
  ex.sem.va = sem_base = 0x30000000ull;
  memset(sem_host, 0, sizeof sem_host); host_view(&ex.sem.dma.view, sem_host, sizeof sem_host);
  ex.region[1].shadow = cmd_shadow; ex.region[1].mem.va = 0x10000000ull; ex.region[1].size = sizeof cmd_shadow;
  ex.stage[0].dma.va = stage_buf; ex.stage[0].va = 0x20000000ull; ex.stage[0].size = sizeof stage_buf / 2;
  ex.stage[1].dma.va = stage_buf + sizeof stage_buf / 2; ex.stage[1].va = 0x20000000ull + sizeof stage_buf / 2; ex.stage[1].size = sizeof stage_buf / 2;
  ex.inline_upload = 1; ex.inline_pend_max = 16; ex.inline_pend_bytes_max = 8192;
  ex.inline_max = 4096;
  nev = 0; batch = 0; nplaced = 0; cur = &ex;
  h_fail_cmd = h_fail_submit = h_retire = h_fail_launch = h_fail_copy = h_fail_ring = h_gsp_fault = 0;
  h_enter_want = 0; h_place_wrap = 0;
  memset(h_owed, 0, sizeof h_owed);
  return &ex;
}
// a launch as tinynv_exec_run leaves it: one more descriptor in the pending chain, one more timeline value reserved
static void launch(tinynv_exec_t *ex, uint64_t qmd_va) {
  memset(&ex->chain[ex->nchain], 0, sizeof ex->chain[ex->nchain]);
  ex->chain[ex->nchain].va = qmd_va;
  ex->chain[ex->nchain].host = qmd_host[ex->nchain];
  ex->nchain++;
  ex->reserved++;
  pthread_mutex_lock(&h_mu);
  if (nplaced < 256) { placed[nplaced].va = qmd_va; placed[nplaced++].value = ex->reserved; }
  pthread_mutex_unlock(&h_mu);
}
__attribute__((unused)) static int count(int kind) { int n = 0; for (int i = 0; i < nev; i++) n += ev[i].kind == kind; return n; }
#endif
