// Ported from macuda 4dfe821 cuda-shim/libtinynv/test/test_ce_route.c (phase 1b skeleton; libicuda/docs/port-status.md).
// TINYNV_CE_ROUTE's ordering, checked without a card: what every batch acquires when bulk host-to-device chunks go to a
// copy-engine channel of their own, and what happens when that channel cannot be brought up.
//
// As test_upload_order: the REAL exec.c runs against recording stand-ins for the command encoders and the submit. Each
// submit closes a batch and names its queue: compute, copy (the graphics group's copy queue) or ce (the dedicated
// channel). The semaphore memory is mirrored so that waits complete; ORDER is judged from the record, never from it.
//
// Every arm is also run through one invariant, the one a hang on the card would come from: NO ACQUIRE NAMES A VALUE
// WHOSE RELEASING BATCH HAS NOT BEEN SUBMITTED BEFORE IT (submitted_only below).
//
// Arms (stage A, conservative):
//   chain then routed   launch A pending, a 2-chunk upload, launch B -> A's batch goes out BEFORE the first ce batch
//                       (the pending chain is kicked, not waited for); each ce batch acquires compute >= A; the second
//                       chunk does not re-acquire it; B's batch acquires ce >= the last chunk
//   held then routed    a held inline upload, then a routed upload -> the inline bytes go out in a compute batch of their
//                       own, before the ce batch, which acquires that batch's value
//   copy-queue work     a device-to-device copy, a routed upload, another copy -> the ce batch acquires the first copy's
//                       value on the copy slot; the second copy's batch acquires the ce value
//   staging reuse       three chunks through two staging buffers -> the third chunk's memcpy waits (on the CPU) for the
//                       ce value of the first, the chunk that read the same buffer
//   download after      a routed upload, then a download through staging buffer 0 -> the CPU waits for the ce value of
//                       the chunk that read buffer 0 before the download's copy writes it
//   idle covers ce      tinynv_exec_idle waits on the ce timeline too
//   routing off         the same guest calls with ce_route 0 -> no ce batch, no acquire on the ce slot
//   fallback            TINYNV_CE_ROUTE unset / group not ready / TINYNV_SYNC / allocation refused / self-check bytes
//                       wrong / self-check never completes -> ce_route stays 0, nothing half-set; set up whole -> 1
#include "exec.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

// ---- the record ----
enum { EV_WAIT, EV_INLINE, EV_LAUNCH, EV_BARRIER, EV_RELEASE, EV_COPY, EV_SUBMIT, EV_SETOBJ, EV_CPUWAIT_CE, EV_CPUWAIT_GFX };
enum { Q_COMPUTE, Q_COPY, Q_CE };
static const char *QN[] = {"compute", "copy", "ce"};
static struct { int kind, batch; uint64_t a, b; } ev[1024];
static int nev, batch;
static uint64_t sem_base;
static void rec(int kind, uint64_t a, uint64_t b) { if (nev < 1024) { ev[nev].kind = kind; ev[nev].batch = batch; ev[nev].a = a; ev[nev].b = b; nev++; } }
static int take(tinynv_cmdbuf_t *c, uint32_t dwords) {
  if (c->n + dwords > c->cap) return tinynv_fail("the batch was sized for %u dwords and needs %u", c->cap, c->n + dwords);
  c->n += dwords;
  return 0;
}
static uint64_t slot_of(uint64_t addr) { return (addr - sem_base) / 128; }

// ---- the CE bring-up's host buffer (tinynv_mm_alloc_buffer stand-in) ----
static uint8_t ce_host[1 << 16] __attribute__((aligned(4096)));
static const uint64_t CE_VA = 0x40000000ull;
static int alloc_fail, copy_corrupt, ce_hold;
// ce_submit_fail = n: the n-th copy-channel submission from now fails, latching the submit path as submit.c does
static int ce_submit_fail;

// ---- recording stand-ins (dword counts as in submit.c) ----
int tinynv_cmd_wait(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_WAIT, slot_of(addr), value); return take(c, 6); }
int tinynv_cmd_inline_upload(tinynv_cmdbuf_t *c, uint64_t dst, const void *src, uint32_t n) { (void)src; rec(EV_INLINE, dst, n); return take(c, TINYNV_INLINE_DWORDS(n)); }
int tinynv_cmd_launch(tinynv_cmdbuf_t *c, uint64_t qmd_addr) { rec(EV_LAUNCH, qmd_addr, 0); return take(c, 4); }
int tinynv_cmd_memory_barrier(tinynv_cmdbuf_t *c) { rec(EV_BARRIER, 0, 0); return take(c, 2); }
int tinynv_cmd_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_RELEASE, slot_of(addr), value); return take(c, 8); }
int tinynv_cmd_release_clocked(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { return tinynv_cmd_release(c, addr, value); }
int tinynv_cmd_copy_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { rec(EV_RELEASE, slot_of(addr), value); return take(c, 6); }
int tinynv_cmd_copy(tinynv_cmdbuf_t *c, uint64_t dst, uint64_t src, uint64_t bytes) {
  rec(EV_COPY, dst, bytes);
  // a host-to-host copy inside the CE buffer (the bring-up's self-check) is carried out, unless told to corrupt it
  if (!copy_corrupt && dst >= CE_VA && src >= CE_VA && dst + bytes <= CE_VA + sizeof ce_host && src + bytes <= CE_VA + sizeof ce_host)
    memcpy(ce_host + (dst - CE_VA), ce_host + (src - CE_VA), bytes);
  return take(c, 9u * (uint32_t)((bytes + (1ull << 31) - 1) >> 31));
}
int tinynv_cmd_set_object(tinynv_cmdbuf_t *c, uint32_t subch, uint32_t cls) { rec(EV_SETOBJ, subch, cls); return take(c, 2); }
int tinynv_cmd_copy_setup(tinynv_cmdbuf_t *c, uint64_t sem_addr, uint64_t sem_value, uint32_t copy_class) {
  if (tinynv_cmd_wait(c, sem_addr, sem_value)) return -1;
  if (tinynv_cmd_set_object(c, 4, copy_class)) return -1;
  return tinynv_cmd_release(c, sem_addr, sem_value + 1);
}
int tinynv_cmd_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { (void)addr; (void)value; return take(c, 6); }
int tinynv_cmd_copy_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value) { (void)addr; (void)value; return take(c, 6); }

static tinynv_exec_t *cur;
static uint8_t sem_host[4096] __attribute__((aligned(128)));
static struct { uint64_t va, value; } placed[64];
static int nplaced;
static uint64_t ce_held;   // ce_hold: the highest ce release submitted and not yet mirrored
// gfx_hold: graphics releases (and launched descriptors' values) are held, as a busy compute engine would hold them, and
// land only when exec.c rings from inside its host wait for a routed copy's dependencies (ce_gfx_waiting). Every ce
// batch submitted meanwhile is checked: an acquire on a graphics value not yet released is a channel parked on an
// acquire - hazard H1, an RC error after ~2 s on the card.
static int gfx_hold, ce_parked;
static uint64_t gfx_held[2];
static void mirror(int slot, uint64_t v) { uint64_t o; memcpy(&o, sem_host + slot * 128, 8); if (v > o) memcpy(sem_host + slot * 128, &v, 8); }
int tinynv_submit(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) {
  (void)cmdbuf_va; (void)dwords;
  int qi = q == &g->gsp.ce_copy_q ? Q_CE : q == &g->gsp.copy_q ? Q_COPY : Q_COMPUTE;
  if (g->submit_broken) return tinynv_fail("test: the submit path is stopped (%s)", g->submit_why);
  if (qi == Q_CE && ce_submit_fail && --ce_submit_fail == 0) {
    g->submit_broken = 1;
    snprintf(g->submit_why, sizeof g->submit_why, "ce_submit_fail");
    return tinynv_fail("test: the copy channel's submission failed (ce_submit_fail)");
  }
  for (int i = 0; i < nev && cur && cur->flush_n > 1; i++)   // a chain's linked descriptors, as test_upload_order
    if (ev[i].batch == batch && ev[i].kind == EV_LAUNCH && ev[i].b == 0 && ev[i].a == cur->chain[0].va) {
      int links = cur->flush_n - 1;
      if (nev + links > 1024) break;
      memmove(&ev[i + 1 + links], &ev[i + 1], (size_t)(nev - i - 1) * sizeof ev[0]);
      for (int k = 0; k < links; k++) { ev[i + 1 + k].kind = EV_LAUNCH; ev[i + 1 + k].batch = batch; ev[i + 1 + k].a = cur->chain[1 + k].va; ev[i + 1 + k].b = 1; }
      nev += links;
      break;
    }
  for (int i = 0; i < nev; i++) {
    if (ev[i].batch != batch) continue;
    if (ev[i].kind == EV_RELEASE && ev[i].a < 3) {
      if (ev[i].a == 2 && ce_hold) { if (ev[i].b > ce_held) ce_held = ev[i].b; }
      else if (ev[i].a < 2 && gfx_hold) { if (ev[i].b > gfx_held[ev[i].a]) gfx_held[ev[i].a] = ev[i].b; }
      else mirror((int)ev[i].a, ev[i].b);
    }
    if (ev[i].kind == EV_LAUNCH) for (int k = 0; k < nplaced; k++) if (placed[k].va == ev[i].a) {
      if (gfx_hold) { if (placed[k].value > gfx_held[0]) gfx_held[0] = placed[k].value; }
      else mirror(0, placed[k].value);
    }
    if (qi == Q_CE && ev[i].kind == EV_WAIT && ev[i].a < 2) {
      uint64_t have; memcpy(&have, sem_host + ev[i].a * 128, 8);
      if (ev[i].b > have) ce_parked++;
    }
  }
  rec(EV_SUBMIT, (uint64_t)qi, 0); batch++; return 0;
}
// Ringing is where a held ce release lands (ce_hold == 1): a CPU wait on the ce slot rings first, so the record shows
// the wait (EV_CPUWAIT_CE) at the point it happened. ce_hold == 2 never lands it: a channel that never completes.
int tinynv_submit_ring(tinynv_gpu_t *g) {
  (void)g;
  if (ce_hold == 1 && ce_held) { rec(EV_CPUWAIT_CE, ce_held, 0); mirror(2, ce_held); ce_held = 0; }
  if (gfx_hold && cur && cur->ce_gfx_waiting) {
    rec(EV_CPUWAIT_GFX, gfx_held[0], gfx_held[1]);
    for (int q = 0; q < 2; q++) { mirror(q, gfx_held[q]); gfx_held[q] = 0; }
  }
  return 0;
}
int tinynv_submit_stage(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords) { return tinynv_submit(g, q, cmdbuf_va, dwords); }
uint64_t tinynv_arena_place(const tinynv_exec_region_t *rg, uint64_t bytes, uint64_t align, int *wrap) {
  (void)align; *wrap = 0; uint64_t off = rg->next; ((tinynv_exec_region_t *)rg)->next += (bytes + 255) & ~255ull; return off;
}
uint64_t tinynv_arena_enter(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) { (void)rg; (void)off; (void)bytes; return 0; }
void tinynv_arena_take(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes) { (void)rg; (void)off; (void)bytes; }
void tinynv_arena_submitted(tinynv_exec_region_t *rg, uint64_t value) { (void)rg; (void)value; }
void tinynv_arena_mark(tinynv_exec_region_t *rg, uint64_t lo, uint64_t hi, uint64_t value) { (void)rg; (void)lo; (void)hi; (void)value; }
int tinynv_arena_rewind(tinynv_exec_region_t *rg) { (void)rg; return 0; }
int tinynv_qmd_link_check(const tinynv_qmd_t *q, int releases, uint64_t want_payload, uint64_t next_va, const char **why) {
  (void)q; (void)releases; (void)want_payload; (void)next_va; (void)why; return 0;
}
int tinynv_qmd_membar(tinynv_qmd_t *q, int membar) { (void)q; (void)membar; return 0; }
int tinynv_qmd_release_clear(tinynv_qmd_t *q) { (void)q; return 0; }
int tinynv_gsp_poll(tinynv_gpu_t *g) { (void)g; return 0; }
void tinynv_note_host_write(const void *dst, size_t n, const char *what) { (void)dst; (void)n; (void)what; }
void tinynv_note_host_region(const void *base, size_t n, const char *what) { (void)base; (void)n; (void)what; }
// the three FAKE_EXEC_CE_ROUTE takes out of fake_exec_unreachable.c
int tinynv_mm_alloc_buffer(tinynv_mm_t *mm, uint64_t size, int host, int cpu_access, int uncached, int force_devmem,
                           int zero, tinynv_vmap_t *out) {
  (void)mm; (void)host; (void)cpu_access; (void)uncached; (void)force_devmem; (void)zero;
  if (alloc_fail || size > sizeof ce_host) return tinynv_fail("the allocator refused (test)");
  memset(out, 0, sizeof *out);
  out->va = CE_VA; out->size = size; out->dma.va = ce_host;
  return 0;
}
void tinynv_queue_state(tinynv_gpu_t *g, tinynv_queue_t *q, uint32_t *get, uint32_t *put, uint64_t *published) {
  (void)g; (void)q; *get = *put = 0; *published = 0;
}
void tinynv_vmap_free(tinynv_mm_t *mm, tinynv_vmap_t *m) { (void)mm; memset(m, 0, sizeof *m); }

// ---- an exec with no card behind it ----
#define STAGE_HALF (16u << 20)   // exec.c's STAGE_BYTES: an upload is cut into chunks of this, whatever the buffer size
static uint8_t *stage_buf;
static uint8_t cmd_shadow[1 << 20], qmd_host[TINYNV_EXEC_CHAIN_MAX][TINYNV_QMD_BYTES];
static tinynv_gpu_t *gpu;
// port: a DMA view is an icd_bar_t on a device (icuda_pci.h), so it needs one whose gate passes: host memory, on the
// null device (macuda's view was a bare pointer)
static void host_view(icd_bar_t *v, void *p, size_t n) {
  static icd_dev_t *d;
  if (!d && icd_open_null(0, &d) != ICD_OK) { fprintf(stderr, "null device: %s\n", icd_last_error()); exit(2); }
  *v = (icd_bar_t){.ptr = p, .base = 0, .size = n, .index = -1, .flags = ICD_WIN_HOST, .dev = d, .ops = NULL};
}

static tinynv_exec_t *fresh(int route) {
  static tinynv_exec_t ex;
  memset(&ex, 0, sizeof ex);
  if (!gpu) gpu = calloc(1, sizeof *gpu);
  if (!stage_buf) stage_buf = malloc(2ull * STAGE_HALF);
  memset(&gpu->gsp.ce_copy_q, 0, sizeof gpu->gsp.ce_copy_q);
  gpu->gsp.ce_copy_q.entries = 64; gpu->gsp.ce_ready = 1; gpu->gsp.ce_engine = 0xb;
  gpu->gsp.ce_runlist = 1; gpu->gsp.channel_runlist = 0;
  ex.g = gpu;
  ex.sem.va = sem_base = 0x30000000ull;
  memset(sem_host, 0, sizeof sem_host); host_view(&ex.sem.dma.view, sem_host, sizeof sem_host);
  ex.region[1].shadow = cmd_shadow; ex.region[1].mem.va = 0x10000000ull; ex.region[1].size = sizeof cmd_shadow;
  ex.stage[0].dma.va = stage_buf; ex.stage[0].va = 0x20000000ull; ex.stage[0].size = STAGE_HALF;
  ex.stage[1].dma.va = stage_buf + STAGE_HALF; ex.stage[1].va = 0x20000000ull + STAGE_HALF; ex.stage[1].size = STAGE_HALF;
  ex.inline_upload = 1; ex.inline_pend_max = 16; ex.inline_pend_bytes_max = 8192;
  ex.inline_max = 4096;
  if (route) {   // as tinynv_exec_ce_route_init leaves it: the bring-up used ce values 1 (bind) and 2 (self-check)
    ex.ce_route = 1;
    ex.ce_cmd.va = CE_VA; ex.ce_cmd.dma.va = ce_host; ex.ce_cmd.size = sizeof ce_host;
    ex.ce_reserved = 2; ex.ce_cmd_val[1] = 1; ex.ce_cmd_val[2] = 2; ex.ce_acq[0] = ex.ce_acq[1] = 2;
    uint64_t two = 2; memcpy(sem_host + 256, &two, 8);
  }
  nev = 0; batch = 0; nplaced = 0; cur = &ex; ce_hold = 0; ce_held = 0; copy_corrupt = 0; alloc_fail = 0;
  gfx_hold = 0; ce_parked = 0; gfx_held[0] = gfx_held[1] = 0;
  return &ex;
}
static void launch(tinynv_exec_t *ex, uint64_t qmd_va) {
  memset(&ex->chain[ex->nchain], 0, sizeof ex->chain[ex->nchain]);
  ex->chain[ex->nchain].va = qmd_va;
  ex->chain[ex->nchain].host = qmd_host[ex->nchain];
  ex->nchain++;
  ex->reserved++;
  tinynv_exec_order_launch(ex, ex->reserved);   // tinynv_exec_run's bookkeeping, for the stream in ex->ord
  placed[nplaced].va = qmd_va; placed[nplaced++].value = ex->reserved;
}
static void show(const char *arm) {
  printf("  %s:", arm);
  for (int i = 0; i < nev; i++) {
    if (ev[i].kind == EV_SUBMIT) printf(" |%s", QN[ev[i].a]);
    else if (ev[i].kind == EV_WAIT) printf(" wait(%s>=%llu)", QN[ev[i].a], (unsigned long long)ev[i].b);
    else if (ev[i].kind == EV_RELEASE) printf(" rel(%s=%llu)", QN[ev[i].a], (unsigned long long)ev[i].b);
    else if (ev[i].kind == EV_BARRIER) continue;
    else if (ev[i].kind == EV_LAUNCH) printf(" %s(%#llx)", ev[i].b ? "link" : "launch", (unsigned long long)ev[i].a);
    else if (ev[i].kind == EV_INLINE) printf(" inline(%#llx)", (unsigned long long)ev[i].a);
    else if (ev[i].kind == EV_COPY) printf(" copy(%#llx)", (unsigned long long)ev[i].a);
    else if (ev[i].kind == EV_SETOBJ) printf(" setobj(%#llx)", (unsigned long long)ev[i].b);
    else if (ev[i].kind == EV_CPUWAIT_CE) printf(" CPU-WAIT(ce>=%llu)", (unsigned long long)ev[i].a);
    else if (ev[i].kind == EV_CPUWAIT_GFX) printf(" CPU-WAIT(compute>=%llu)", (unsigned long long)ev[i].a);
  }
  printf("\n");
}
// the queue a batch went to
static int bq(int b) { for (int i = 0; i < nev; i++) if (ev[i].kind == EV_SUBMIT && ev[i].batch == b) return (int)ev[i].a; return -1; }
// the n-th (0-based) batch on queue q, or -1
static int nth_batch(int q, int n) { for (int i = 0; i < nev; i++) if (ev[i].kind == EV_SUBMIT && (int)ev[i].a == q && n-- == 0) return ev[i].batch; return -1; }
// the highest wait on `slot` inside batch b, 0 if none
static uint64_t waits_in(int b, int slot) { uint64_t m = 0; for (int i = 0; i < nev; i++) if (ev[i].batch == b && ev[i].kind == EV_WAIT && (int)ev[i].a == slot && ev[i].b > m) m = ev[i].b; return m; }
static uint64_t rel_in(int b, int slot) { for (int i = 0; i < nev; i++) if (ev[i].batch == b && ev[i].kind == EV_RELEASE && (int)ev[i].a == slot) return ev[i].b; return 0; }
static int first(int kind, uint64_t a) { for (int i = 0; i < nev; i++) if (ev[i].kind == kind && ev[i].a == a) return i; return -1; }
static int count_q(int q) { int n = 0; for (int i = 0; i < nev; i++) if (ev[i].kind == EV_SUBMIT && (int)ev[i].a == q) n++; return n; }

// THE invariant: every acquire names a value some EARLIER-SUBMITTED batch releases (a launched descriptor releases the
// value the test placed for it). `base` is what the slots held before the record started.
static void submitted_only(const char *arm, const uint64_t base[3]) {
  uint64_t done[3] = {base[0], base[1], base[2]}, mine[3] = {0, 0, 0};
  for (int i = 0; i < nev; i++) {
    if (ev[i].kind == EV_WAIT && ev[i].a < 3)
      CHECK(ev[i].b <= done[ev[i].a], "%s: batch %d acquires %s >= %llu, and only %llu has been released by a submitted batch",
            arm, ev[i].batch, QN[ev[i].a], (unsigned long long)ev[i].b, (unsigned long long)done[ev[i].a]);
    if (ev[i].kind == EV_RELEASE && ev[i].a < 3 && ev[i].b > mine[ev[i].a]) mine[ev[i].a] = ev[i].b;
    if (ev[i].kind == EV_LAUNCH) for (int k = 0; k < nplaced; k++) if (placed[k].va == ev[i].a && placed[k].value > mine[0]) mine[0] = placed[k].value;
    if (ev[i].kind == EV_SUBMIT) for (int s = 0; s < 3; s++) { if (mine[s] > done[s]) done[s] = mine[s]; mine[s] = 0; }
  }
}

int main(void) {
  const uint64_t A = 0xA000, B = 0xB000, U = 0x5000000, D = 0x6000000;
  uint8_t *data = calloc(3, STAGE_HALF);
  const uint64_t base_route[3] = {0, 0, 2}, base_off[3] = {0, 0, 0};

  { // chain then routed: the pending chain is kicked first, the ce batches wait for it, B waits for the ce batches
    tinynv_exec_t *ex = fresh(1);
    launch(ex, A);
    CHECK(!tinynv_exec_upload(ex, U, data, 2 * STAGE_HALF), "chain/routed: upload: %s", tinynv_last_error());
    launch(ex, B);
    CHECK(!tinynv_exec_flush(ex), "chain/routed: flush: %s", tinynv_last_error());
    show("chain then routed");
    submitted_only("chain/routed", base_route);
    int a = first(EV_LAUNCH, A), ce0 = nth_batch(Q_CE, 0), ce1 = nth_batch(Q_CE, 1), b = first(EV_LAUNCH, B);
    CHECK(count_q(Q_CE) == 2, "chain/routed: %d ce batches for a 2-chunk upload, want 2", count_q(Q_CE));
    CHECK(count_q(Q_COPY) == 0 || first(EV_COPY, U) < 0 || bq(ev[first(EV_COPY, U)].batch) == Q_CE,
          "chain/routed: a chunk went to the graphics copy queue");
    CHECK(a >= 0 && ce0 >= 0 && ev[a].batch < ce0, "chain/routed: launch A was not submitted before the first routed chunk");
    CHECK(ce0 >= 0 && waits_in(ce0, Q_COMPUTE) >= 1, "chain/routed: the first chunk does not acquire compute >= 1 (launch A)");
    CHECK(ce1 >= 0 && waits_in(ce1, Q_COMPUTE) == 0, "chain/routed: the second chunk re-acquires a compute value already acquired");
    CHECK(ce0 >= 0 && rel_in(ce0, Q_CE) == 3 && ce1 >= 0 && rel_in(ce1, Q_CE) == 4,
          "chain/routed: the ce batches release %llu, %llu on the ce slot, want 3, 4 (their own counter)",
          (unsigned long long)rel_in(ce0, Q_CE), (unsigned long long)rel_in(ce1, Q_CE));
    CHECK(b >= 0 && waits_in(ev[b].batch, Q_CE) == 4, "chain/routed: launch B's batch acquires ce >= %llu, want 4 (the last chunk)",
          (unsigned long long)(b >= 0 ? waits_in(ev[b].batch, Q_CE) : 0));
    CHECK(ex->stage_pend_ce[0] == 3 && ex->stage_pend_ce[1] == 4 && !ex->stage_pend[0] && !ex->stage_pend[1],
          "chain/routed: staging buffers record ce %llu/%llu and copy %llu/%llu, want ce 3/4 and nothing on the copy queue",
          (unsigned long long)ex->stage_pend_ce[0], (unsigned long long)ex->stage_pend_ce[1],
          (unsigned long long)ex->stage_pend[0], (unsigned long long)ex->stage_pend[1]);
  }
  { // held then routed: the held bytes are flushed in a compute batch before the routed copy, which waits for it
    tinynv_exec_t *ex = fresh(1);
    CHECK(!tinynv_exec_upload(ex, 0x7000, data, 16), "held/routed: small upload: %s", tinynv_last_error());
    CHECK(ex->inline_pend_n == 1, "held/routed: the small upload was not held (%u held)", ex->inline_pend_n);
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "held/routed: upload: %s", tinynv_last_error());
    show("held then routed");
    submitted_only("held/routed", base_route);
    int u = first(EV_INLINE, 0x7000), ce0 = nth_batch(Q_CE, 0);
    CHECK(u >= 0 && bq(ev[u].batch) == Q_COMPUTE, "held/routed: the held bytes did not go out in a compute batch");
    CHECK(u >= 0 && ce0 > ev[u].batch, "held/routed: the held bytes were not submitted before the routed chunk");
    uint64_t rel = u >= 0 ? rel_in(ev[u].batch, Q_COMPUTE) : 0;
    CHECK(rel && ce0 >= 0 && waits_in(ce0, Q_COMPUTE) >= rel,
          "held/routed: the routed chunk acquires compute >= %llu, not the held batch's %llu",
          (unsigned long long)(ce0 >= 0 ? waits_in(ce0, Q_COMPUTE) : 0), (unsigned long long)rel);
    CHECK(ex->inline_pend_n == 0, "held/routed: bytes still held after the routed upload");
  }
  { // copy-queue work on both sides of a routed chunk
    tinynv_exec_t *ex = fresh(1);
    CHECK(!tinynv_exec_copy(ex, D, D + 0x100000, 4096), "copyq: first copy: %s", tinynv_last_error());
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "copyq: upload: %s", tinynv_last_error());
    CHECK(!tinynv_exec_copy(ex, D + 0x200000, U, 4096), "copyq: second copy: %s", tinynv_last_error());
    show("copy-queue work");
    submitted_only("copyq", base_route);
    int c0 = nth_batch(Q_COPY, 0), ce0 = nth_batch(Q_CE, 0), c1 = nth_batch(Q_COPY, 1);
    uint64_t r0 = c0 >= 0 ? rel_in(c0, Q_COPY) : 0;
    CHECK(r0 && ce0 >= 0 && waits_in(ce0, Q_COPY) >= r0, "copyq: the routed chunk does not acquire the earlier copy (copy >= %llu)",
          (unsigned long long)r0);
    CHECK(c1 >= 0 && waits_in(c1, Q_CE) == 3, "copyq: the copy after the routed chunk acquires ce >= %llu, want 3",
          (unsigned long long)(c1 >= 0 ? waits_in(c1, Q_CE) : 0));
  }
  { // staging reuse: the third chunk refills buffer 0 only after the first chunk's ce value (CPU wait)
    tinynv_exec_t *ex = fresh(1);
    ce_hold = 1;
    CHECK(!tinynv_exec_upload(ex, U, data, 3 * STAGE_HALF), "reuse: upload: %s", tinynv_last_error());
    show("staging reuse");
    submitted_only("reuse", base_route);
    int ce2 = nth_batch(Q_CE, 2), w = -1;
    for (int i = 0; i < nev; i++) if (ev[i].kind == EV_CPUWAIT_CE && ev[i].a >= 3) { w = i; break; }
    CHECK(w >= 0 && ce2 >= 0 && ev[w].batch <= ce2, "reuse: the third chunk was built before the CPU waited for the first (ce >= 3)");
  }
  { // download after a routed chunk read staging buffer 0
    tinynv_exec_t *ex = fresh(1);
    ce_hold = 1;
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "download: upload: %s", tinynv_last_error());
    static uint8_t out[256];
    CHECK(!tinynv_exec_download(ex, out, U, sizeof out), "download: %s", tinynv_last_error());
    show("download after routed");
    submitted_only("download", base_route);
    int w = -1, dc = -1;
    for (int i = 0; i < nev; i++) if (ev[i].kind == EV_CPUWAIT_CE && ev[i].a >= 3 && w < 0) w = i;
    for (int i = 0; i < nev; i++) if (ev[i].kind == EV_COPY && ev[i].a == ex->stage[0].va) dc = i;
    CHECK(w >= 0 && dc >= 0 && w < dc, "download: the copy into staging buffer 0 was built before the CPU saw the routed chunk (ce >= 3) finish");
    CHECK(ex->stage_pend_ce[0] == 0, "download: staging buffer 0 still records a ce reader");
  }
  { // idle covers the ce timeline
    tinynv_exec_t *ex = fresh(1);
    ce_hold = 1;
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "idle: upload: %s", tinynv_last_error());
    // ce_high is what the ce slot was last READ as: nothing has looked at it yet, and idle must look until it holds 3
    // (any ring lands the held release, so the record alone cannot tell idle's wait from someone else's ring)
    CHECK(ex->ce_high < 3, "idle: the ce slot was already read as %llu before the idle", (unsigned long long)ex->ce_high);
    CHECK(!tinynv_exec_idle(ex), "idle: %s", tinynv_last_error());
    CHECK(ex->ce_high >= 3, "idle: tinynv_exec_idle returned without reading the ce channel at 3 (read %llu)", (unsigned long long)ex->ce_high);
  }
  { // routing off: identical calls, nothing on the ce channel or its slot
    tinynv_exec_t *ex = fresh(0);
    launch(ex, A);
    CHECK(!tinynv_exec_upload(ex, 0x7000, data, 16), "off: small: %s", tinynv_last_error());
    CHECK(!tinynv_exec_upload(ex, U, data, 2 * STAGE_HALF), "off: upload: %s", tinynv_last_error());
    CHECK(!tinynv_exec_copy(ex, D, U, 4096), "off: copy: %s", tinynv_last_error());
    launch(ex, B);
    CHECK(!tinynv_exec_idle(ex), "off: idle: %s", tinynv_last_error());
    show("routing off");
    submitted_only("off", base_off);
    int on_ce = 0; for (int i = 0; i < nev; i++) if ((ev[i].kind == EV_WAIT || ev[i].kind == EV_RELEASE) && ev[i].a == 2) on_ce++;
    CHECK(count_q(Q_CE) == 0 && on_ce == 0, "off: %d ce batches and %d ce-slot methods with routing off", count_q(Q_CE), on_ce);
    CHECK(count_q(Q_COPY) >= 3, "off: the chunks did not go to the graphics copy queue");
  }

  { // the engine TINYNV_CE_ROUTE picks when TINYNV_CE_GROUP names none: the lowest COPYn off the compute runlist
    const uint32_t e3060[] = {0x1, 0x9, 0xa, 0xb, 0xc, 0xd}, r3060[] = {0, 0, 0, 1, 2, 8};   // the RTX 3060's table
    const uint32_t e3060s[] = {0xd, 0xc, 0x1, 0xb, 0xa, 0x9}, r3060s[] = {8, 2, 0, 1, 0, 0}; // the same, listed shuffled
    const uint32_t eall[] = {0x1, 0x9, 0xa}, rall[] = {0, 0, 0};
    CHECK(tinynv_ce_route_pick(e3060, r3060, 6, 0) == 0xb, "pick: the 3060 table gives %#x, want 0xb", tinynv_ce_route_pick(e3060, r3060, 6, 0));
    CHECK(tinynv_ce_route_pick(e3060s, r3060s, 6, 0) == 0xb, "pick: the 3060 table out of order gives %#x, want 0xb", tinynv_ce_route_pick(e3060s, r3060s, 6, 0));
    CHECK(tinynv_ce_route_pick(eall, rall, 3, 0) == 0, "pick: every copy engine on the compute runlist gives %#x, want 0", tinynv_ce_route_pick(eall, rall, 3, 0));
    CHECK(tinynv_ce_route_pick(e3060, r3060, 6, 1) == 0x9, "pick: compute on runlist 1 gives %#x, want 0x9", tinynv_ce_route_pick(e3060, r3060, 6, 1));
  }

  // ---- stage B: per-stream ordering. ex->ord is what tinynv.c sets for the length of each call; NULL is legacy ----
  static tinynv_exec_order_t sa, sb, sc;
#define ON(ex, o) ((ex)->ord = (o))
#define RESET_STREAMS() (memset(&sa, 0, sizeof sa), memset(&sb, 0, sizeof sb), memset(&sc, 0, sizeof sc))
  { // overlap: a kernel on A, a routed copy on B, another kernel on A - nothing waits for anything on another stream
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sa); launch(ex, A);
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/overlap: upload: %s", tinynv_last_error());
    ON(ex, &sa); launch(ex, B); CHECK(!tinynv_exec_flush(ex), "B/overlap: flush: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: overlap");
    submitted_only("B/overlap", base_route);
    int a = first(EV_LAUNCH, A), ce0 = nth_batch(Q_CE, 0), b = first(EV_LAUNCH, B);
    CHECK(a >= 0 && ce0 >= 0 && ev[a].batch < ce0, "B/overlap: A's pending chain was not handed over before the routed copy");
    CHECK(ce0 >= 0 && !waits_in(ce0, Q_COMPUTE) && !waits_in(ce0, Q_COPY), "B/overlap: B's copy acquires a graphics value (compute %llu, copy %llu); B has no graphics work",
          (unsigned long long)waits_in(ce0, Q_COMPUTE), (unsigned long long)waits_in(ce0, Q_COPY));
    CHECK(b >= 0 && !waits_in(ev[b].batch, Q_CE), "B/overlap: A's second kernel acquires ce >= %llu, a copy on another stream",
          (unsigned long long)(b >= 0 ? waits_in(ev[b].batch, Q_CE) : 0));
    CHECK(sb.ce == 3 && sa.ce == 0 && sa.q[0] == 2, "B/overlap: stream records: B.ce %llu (want 3), A.ce %llu (0), A.q0 %llu (2)",
          (unsigned long long)sb.ce, (unsigned long long)sa.ce, (unsigned long long)sa.q[0]);
  }
  { // same stream, copy then kernel (read after write): the kernel's batch acquires the copy
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/raw: upload: %s", tinynv_last_error());
    launch(ex, A); CHECK(!tinynv_exec_flush(ex), "B/raw: flush: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: same-stream RAW");
    submitted_only("B/raw", base_route);
    int a = first(EV_LAUNCH, A);
    CHECK(a >= 0 && waits_in(ev[a].batch, Q_CE) == 3, "B/raw: the kernel after the copy on its stream acquires ce >= %llu, want 3",
          (unsigned long long)(a >= 0 ? waits_in(ev[a].batch, Q_CE) : 0));
  }
  { // same stream, kernel then copy (write after read): the copy acquires the kernel, which is handed over first
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sa); launch(ex, A);
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/war: upload: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: same-stream WAR");
    submitted_only("B/war", base_route);
    int a = first(EV_LAUNCH, A), ce0 = nth_batch(Q_CE, 0);
    CHECK(a >= 0 && ce0 > ev[a].batch && waits_in(ce0, Q_COMPUTE) >= 1, "B/war: the copy does not acquire the kernel before it on its stream (compute >= 1)");
  }
  { // legacy: after every stream's routed copies; and every stream's routed copy after the legacy stream's work
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/legacy: upload: %s", tinynv_last_error());
    ON(ex, NULL); launch(ex, A); CHECK(!tinynv_exec_flush(ex), "B/legacy: flush: %s", tinynv_last_error());
    ON(ex, &sc); CHECK(!tinynv_exec_upload(ex, U + (64u << 20), data, STAGE_HALF), "B/legacy: upload 2: %s", tinynv_last_error());
    ON(ex, NULL); CHECK(!tinynv_exec_upload(ex, U + (128u << 20), data, STAGE_HALF), "B/legacy: upload 3: %s", tinynv_last_error());
    ON(ex, &sa); launch(ex, B); CHECK(!tinynv_exec_flush(ex), "B/legacy: flush 2: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: legacy");
    int bl = first(EV_LAUNCH, B);
    CHECK(bl >= 0 && waits_in(ev[bl].batch, Q_CE) == 5, "B/legacy: stream A's kernel after the legacy stream's copy acquires ce >= %llu, want 5",
          (unsigned long long)(bl >= 0 ? waits_in(ev[bl].batch, Q_CE) : 0));
    submitted_only("B/legacy", base_route);
    int a = first(EV_LAUNCH, A), ce1 = nth_batch(Q_CE, 1);
    CHECK(a >= 0 && waits_in(ev[a].batch, Q_CE) == 3, "B/legacy: the legacy stream's kernel does not acquire stream B's copy (ce >= 3)");
    CHECK(ce1 >= 0 && waits_in(ce1, Q_COMPUTE) >= 1, "B/legacy: stream C's copy does not acquire the legacy stream's kernel (compute >= 1)");
  }
  { // events: record on B after its copy, A waits -> A's kernel acquires it; record on A after a kernel, B waits ->
    // B's copy acquires the kernel. No CPU wait in either direction.
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    uint64_t eq[2], ece; uint32_t eep;
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/event: upload: %s", tinynv_last_error());
    CHECK(!tinynv_exec_flush(ex), "B/event: flush: %s", tinynv_last_error());
    tinynv_exec_order_record(ex, eq, &ece, &eep);
    CHECK(ece == 3, "B/event: the event on B carries ce %llu, want 3", (unsigned long long)ece);
    ON(ex, &sa); tinynv_exec_order_wait(ex, eq, ece, eep);
    launch(ex, A); CHECK(!tinynv_exec_flush(ex), "B/event: flush: %s", tinynv_last_error());
    tinynv_exec_order_record(ex, eq, &ece, &eep);
    ON(ex, &sc); tinynv_exec_order_wait(ex, eq, ece, eep);
    CHECK(!tinynv_exec_upload(ex, U + (64u << 20), data, STAGE_HALF), "B/event: upload 2: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: event record + wait");
    submitted_only("B/event", base_route);
    int a = first(EV_LAUNCH, A), ce1 = nth_batch(Q_CE, 1);
    CHECK(a >= 0 && waits_in(ev[a].batch, Q_CE) == 3, "B/event: A's kernel after waiting on B's event does not acquire B's copy (ce >= 3)");
    CHECK(ce1 >= 0 && waits_in(ce1, Q_COMPUTE) >= 1, "B/event: C's copy after waiting on A's event does not acquire A's kernel (compute >= 1)");
    int cpu = 0; for (int i = 0; i < nev; i++) cpu += ev[i].kind == EV_CPUWAIT_CE;
    CHECK(!cpu, "B/event: a stream wait waited on the CPU");
  }
  { // held inline on a stream: flushed before that stream's routed copy and acquired by it; and held bytes written
    // after a routed copy on the same stream ride a batch that acquires that copy, whichever stream's batch it is
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, 0x7000, data, 16), "B/held: small: %s", tinynv_last_error());
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/held: upload: %s", tinynv_last_error());
    CHECK(!tinynv_exec_upload(ex, U, data, 16), "B/held: small 2: %s", tinynv_last_error());
    ON(ex, &sa); launch(ex, A); CHECK(!tinynv_exec_flush(ex), "B/held: flush: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: held inline");
    submitted_only("B/held", base_route);
    int u = first(EV_INLINE, 0x7000), ce0 = nth_batch(Q_CE, 0), u2 = first(EV_INLINE, U);
    CHECK(u >= 0 && ce0 > ev[u].batch && waits_in(ce0, Q_COMPUTE) >= rel_in(ev[u].batch, Q_COMPUTE),
          "B/held: B's routed copy is not after B's held bytes");
    CHECK(u2 >= 0 && waits_in(ev[u2].batch, Q_CE) == 3, "B/held: bytes held after B's routed copy to the same address ride a batch that does not acquire it (ce >= 3)");
  }
  { // copy-queue work on a stream: after that stream's routed copy, not after another's
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/copyq: upload: %s", tinynv_last_error());
    ON(ex, &sa); CHECK(!tinynv_exec_copy(ex, D, D + 0x100000, 4096), "B/copyq: copy on A: %s", tinynv_last_error());
    ON(ex, &sb); CHECK(!tinynv_exec_copy(ex, D + 0x200000, U, 4096), "B/copyq: copy on B: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: copy-queue work");
    submitted_only("B/copyq", base_route);
    int c0 = nth_batch(Q_COPY, 0), c1 = nth_batch(Q_COPY, 1);
    CHECK(c0 >= 0 && !waits_in(c0, Q_CE), "B/copyq: A's copy acquires B's routed copy");
    CHECK(c1 >= 0 && waits_in(c1, Q_CE) == 3, "B/copyq: B's copy after its routed copy does not acquire it (ce >= 3)");
  }
  { // a kernel still CHAINED (not submitted) on stream A, then a routed copy on the legacy stream: the chain is handed
    // over first and the copy's acquire is taken after that, so it covers the chained launches (not a stale q_last)
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sa); launch(ex, A); launch(ex, B);
    CHECK(ex->nchain == 2 && ex->q_last[0] == 0, "B/legacy-after-chain: the launches are not pending as set up");
    ON(ex, NULL); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/legacy-after-chain: upload: %s", tinynv_last_error());
    show("B: legacy copy after a chained kernel");
    submitted_only("B/legacy-after-chain", base_route);
    int b = first(EV_LAUNCH, B), ce0 = nth_batch(Q_CE, 0);
    CHECK(b >= 0 && ce0 > ev[b].batch && waits_in(ce0, Q_COMPUTE) >= 2,
          "B/legacy-after-chain: the legacy copy acquires compute >= %llu, want >= 2 (both chained launches)",
          (unsigned long long)(ce0 >= 0 ? waits_in(ce0, Q_COMPUTE) : 0));
  }
  { // copy-queue work on stream B (a non-zero fill, a device-to-device copy: anything on gsp.copy_q) BEFORE a routed
    // copy on B to the same bytes: the routed copy must acquire it (write after write). Only submit_batch's note of the
    // caller's work records it - the stream has no launch and no earlier routed copy to carry the value otherwise.
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ON(ex, &sb); CHECK(!tinynv_exec_copy(ex, U, D, 4096), "B/copyq-then-routed: copy: %s", tinynv_last_error());
    CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/copyq-then-routed: upload: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: copy-queue work, then a routed copy, one stream");
    submitted_only("B/copyq-then-routed", base_route);
    int c0 = nth_batch(Q_COPY, 0), ce0 = nth_batch(Q_CE, 0);
    uint64_t r0 = c0 >= 0 ? rel_in(c0, Q_COPY) : 0;
    CHECK(r0 && ce0 > c0 && waits_in(ce0, Q_COPY) >= r0, "B/copyq-then-routed: the routed copy acquires copy >= %llu, want >= %llu (the copy before it on its stream)",
          (unsigned long long)(ce0 >= 0 ? waits_in(ce0, Q_COPY) : 0), (unsigned long long)r0);
  }
  { // H1: kernels on A still RUNNING (their releases held), then a routed copy on A that must follow them. The host waits
    // for them before the ce batch goes out, so the copy channel never sits on an acquire (the ~2 s RC timeout); the
    // acquire is still emitted, already satisfied. TINYNV_CE_NO_HOSTWAIT=1 (the probe's knob) parks it, by design.
    for (int nohw = 0; nohw < 2; nohw++) {
      tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
      ex->ce_no_hostwait = nohw; gfx_hold = 1;
      ON(ex, &sa); launch(ex, A); launch(ex, B);
      CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "H1: upload: %s", tinynv_last_error());
      ON(ex, NULL);
      show(nohw ? "H1: busy compute, then a routed copy after it (TINYNV_CE_NO_HOSTWAIT)" : "H1: busy compute, then a routed copy after it");
      int ce0 = nth_batch(Q_CE, 0), w = -1;
      for (int i = 0; i < nev; i++) if (ev[i].kind == EV_CPUWAIT_GFX) w = i;
      CHECK(ce0 >= 0 && waits_in(ce0, Q_COMPUTE) >= 2, "H1: the routed copy does not acquire the kernels it follows (compute >= 2)");
      if (!nohw) {
        CHECK(ce_parked == 0, "H1: %d ce acquire(s) named a graphics value not yet released: the copy channel would sit on them", ce_parked);
        CHECK(w >= 0 && ev[w].batch <= ce0 && ex->ce_gfx_waits == 1, "H1: the host did not wait for the kernels before the routed copy (%llu waits)",
              (unsigned long long)ex->ce_gfx_waits);
      } else {
        CHECK(ce_parked > 0 && ex->ce_gfx_waits == 0, "H1/no-hostwait: the knob did not leave the acquire to the channel");
      }
    }
  }
  { // TINYNV_CE_CONSERVATIVE: the overlap arm again, now with stage A's ordering
    tinynv_exec_t *ex = fresh(1); RESET_STREAMS();
    ex->ce_conservative = 1;
    ON(ex, &sa); launch(ex, A);
    ON(ex, &sb); CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "B/conservative: upload: %s", tinynv_last_error());
    ON(ex, &sa); launch(ex, B); CHECK(!tinynv_exec_flush(ex), "B/conservative: flush: %s", tinynv_last_error());
    ON(ex, NULL);
    show("B: conservative knob");
    submitted_only("B/conservative", base_route);
    int ce0 = nth_batch(Q_CE, 0), b = first(EV_LAUNCH, B);
    CHECK(ce0 >= 0 && waits_in(ce0, Q_COMPUTE) >= 1, "B/conservative: the copy does not acquire the kernel on the other stream");
    CHECK(b >= 0 && waits_in(ev[b].batch, Q_CE) == 3, "B/conservative: the kernel after does not acquire the copy on the other stream");
  }

  // ---- the bring-up and its fallbacks ----
  struct { const char *name; const char *env; int ready, sync, alloc_fail, corrupt, hold, want; } fb[] = {
    {"unset", NULL, 1, 0, 0, 0, 0, 0},
    {"group not ready", "1", 0, 0, 0, 0, 0, 0},
    {"TINYNV_SYNC", "1", 1, 1, 0, 0, 0, 0},
    {"allocation refused", "1", 1, 0, 1, 0, 0, 0},
    {"self-check bytes wrong", "1", 1, 0, 0, 1, 0, 0},
    {"self-check never completes", "1", 1, 0, 0, 0, 2, 0},
    {"whole", "1", 1, 0, 0, 0, 0, 1},
  };
  for (unsigned k = 0; k < sizeof fb / sizeof fb[0]; k++) {
    tinynv_exec_t *ex = fresh(0);
    gpu->gsp.ce_ready = fb[k].ready;
    ex->sync = fb[k].sync;
    alloc_fail = fb[k].alloc_fail; copy_corrupt = fb[k].corrupt; ce_hold = fb[k].hold;
    if (fb[k].env) setenv("TINYNV_CE_ROUTE", fb[k].env, 1); else unsetenv("TINYNV_CE_ROUTE");
    printf("  fallback/%s:\n", fb[k].name);
    fflush(stdout);
    int rc = tinynv_exec_ce_route_init(ex);
    CHECK(rc == 0, "fallback/%s: the bring-up returned %d; a refusal must fall back, not fail the boot", fb[k].name, rc);
    CHECK(ex->ce_route == fb[k].want, "fallback/%s: ce_route is %d, want %d", fb[k].name, ex->ce_route, fb[k].want);
    if (!fb[k].want) {
      int cleared = !ex->ce_reserved && !ex->ce_acq_q[0] && !ex->ce_acq_q[1];
      for (int s = 0; s < TINYNV_CE_CMD_SLOTS; s++) cleared &= !ex->ce_cmd_val[s];
      CHECK(cleared, "fallback/%s: the ce counter or its slots were left set (ce_reserved %llu)", fb[k].name, (unsigned long long)ex->ce_reserved);
      // and a routing-off upload afterwards goes where it always went
      int before = count_q(Q_CE);
      CHECK(!tinynv_exec_upload(ex, U, data, STAGE_HALF), "fallback/%s: upload: %s", fb[k].name, tinynv_last_error());
      CHECK(count_q(Q_CE) == before, "fallback/%s: an upload after the fallback went to the ce channel", fb[k].name);
    } else {
      show("bring-up");
      CHECK(ex->ce_acq[0] == 2 && ex->ce_acq[1] == 2, "whole: the graphics queues would still acquire the bring-up's ce values");
      CHECK(ex->ce_reserved == 2, "whole: the bring-up used ce values up to %llu, want 2 (bind, self-check)", (unsigned long long)ex->ce_reserved);
      int b0 = nth_batch(Q_CE, 0), b1 = nth_batch(Q_CE, 1);
      int so = -1; for (int i = 0; i < nev; i++) if (ev[i].kind == EV_SETOBJ && ev[i].batch == b0) so = i;
      CHECK(so >= 0 && ev[so].a == 4, "whole: the first ce batch does not bind the copy class on subchannel 4");
      CHECK(b1 >= 0 && first(EV_COPY, CE_VA + (uint64_t)TINYNV_CE_CMD_SLOTS * 512 + 4096) >= 0 && rel_in(b1, Q_CE) == 2,
            "whole: the self-check is not a copy released as ce value 2");
      submitted_only("whole", base_off);
    }
  }
  // (second verifier, 2026-11-20) the bring-up's own submissions failing - the bind (copy.c's setup submit) and the
  // self-check copy (ce_submit). Not a channel to fall back from: the submit path is stopped for the whole gpu and the
  // failed batch may sit in the ring, so the boot fails, poisoned, and nothing more is submitted on any queue
  for (int which = 1; which <= 2; which++) {
    const char *nm = which == 1 ? "bind" : "self-check";
    tinynv_exec_t *ex = fresh(0);
    gpu->gsp.ce_ready = 1;
    ex->sync = 0;
    alloc_fail = copy_corrupt = ce_hold = 0;
    setenv("TINYNV_CE_ROUTE", "1", 1);
    ce_submit_fail = which;
    int rc = tinynv_exec_ce_route_init(ex);
    CHECK(rc == -1 && ex->poisoned && !ex->ce_route, "submit/%s: the bring-up returned %d (poisoned %d, ce_route %d); a "
          "failed submission must fail the boot", nm, rc, ex->poisoned, ex->ce_route);
    int before = nev;
    CHECK(tinynv_exec_upload(ex, U, data, STAGE_HALF) == -1 && nev == before, "submit/%s: an upload after the failed "
          "bring-up went on (%d events)", nm, nev - before);
    ce_submit_fail = 0;
    gpu->submit_broken = 0;
  }
  { // A lost device during the bind wait must poison the exec, not fall back as if routing were optional.
    tinynv_exec_t *ex = fresh(0);
    gpu->gsp.ce_ready = 1;
    gpu->lost.dev = ex->sem.dma.view.dev;
    atomic_store(&gpu->lost.kind, ICD_LOST_CARD);
    ce_hold = 2;
    setenv("TINYNV_CE_ROUTE", "1", 1);
    int rc = tinynv_exec_ce_route_init(ex);
    CHECK(rc == -1 && ex->poisoned && !ex->ce_route, "lost in CE bring-up: rc %d, poison %d, route %d", rc, ex->poisoned, ex->ce_route);
    atomic_store(&gpu->lost.kind, 0);
    gpu->lost.dev = NULL;
  }
  unsetenv("TINYNV_CE_ROUTE");
  printf(fails ? "%d of %d checks failed\n" : "ce route: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
