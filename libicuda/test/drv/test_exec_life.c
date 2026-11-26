// Written for module D (D-H6, D-H7, D-H8, D-M3, D-M4's exec half)
#include "exec_harness.h"
#include "cubin.h"
#include "mmu.h"
#include "qmd.h"
#include "submit.h"
#include <time.h>
#ifndef TEARDOWN
#define TEARDOWN tinynv_exec_put_down
#endif


static uint64_t slot_now(int s) { uint64_t v; memcpy(&v, sem_host + s * 128, 8); return v; }

static int busy(uint64_t va, uint64_t size) {
  for (int s = 0; s < 3; s++) if (h_owed[s] > slot_now(s)) return 1;
  for (unsigned i = 0; cur && i < cur->inline_pend_n; i++)
    if (cur->inline_pend[i].dst >= va && cur->inline_pend[i].dst < va + size) return 1;
  return 0;
}


#define VRAM_STALE 0x5c
static struct { uint64_t va, size; int freed, freed_busy; uint8_t *mem; } al[64];
static int nal, h_fail_alloc, h_vram;
static uint64_t next_va = 0x100000000ull;
int tinynv_mm_alloc_buffer(tinynv_mm_t *mm, uint64_t size, int host, int cpu_access, int uncached, int force_devmem,
                           int zero, tinynv_vmap_t *out) {
  (void)mm; (void)host; (void)uncached; (void)force_devmem; (void)zero;
  if (h_fail_alloc) { h_fail_alloc = 0; return tinynv_fail("test: out of video memory (h_fail_alloc)"); }
  memset(out, 0, sizeof *out);
  out->va = next_va;
  out->size = size;
  next_va += (size + 0xfffffull) & ~0xfffffull;
  next_va += 0x100000;
  if (cpu_access && size) out->dma.va = calloc(1, (size_t)size);
  if (nal < 64) {
    al[nal].va = out->va; al[nal].size = size; al[nal].freed = al[nal].freed_busy = 0; al[nal].mem = NULL;
    if (h_vram && size && (al[nal].mem = malloc((size_t)size))) memset(al[nal].mem, VRAM_STALE, (size_t)size);
    nal++;
  }
  return 0;
}
static int nfreed;
void tinynv_vmap_free(tinynv_mm_t *mm, tinynv_vmap_t *m) {
  (void)mm;
  if (!m->size) return;
  nfreed++;
  int mine = 0;
  for (int i = 0; i < nal; i++)
    if (al[i].va == m->va && !al[i].freed) {
      al[i].freed = 1; al[i].freed_busy = busy(m->va, m->size); mine = 1;
      free(al[i].mem); al[i].mem = NULL;
    }
  if (mine) free(m->dma.va);
  memset(m, 0, sizeof *m);
}
static int vram_bad;
static uint8_t *vram_at(uint64_t va, uint64_t n) {
  const tinynv_vmap_t *st = &cur->stage[0];
  if (va >= st->va && va + n <= st->va + st->size) return (uint8_t *)st->dma.va + (va - st->va);
  for (int i = 0; i < nal; i++)
    if (al[i].mem && va >= al[i].va && va + n <= al[i].va + al[i].size) return al[i].mem + (va - al[i].va);
  return NULL;
}
static void vram_copy(uint64_t dst, uint64_t src, uint64_t n) {
  uint8_t *d = vram_at(dst, n), *s = vram_at(src, n);
  if (!d || !s) { vram_bad++; return; }
  memmove(d, s, (size_t)n);
}
static void vram_on(void) { h_vram = 1; vram_bad = 0; h_copy_mem = vram_copy; }
static void vram_off(void) {
  h_vram = 0; h_copy_mem = NULL;
  for (int i = 0; i < nal; i++) { free(al[i].mem); al[i].mem = NULL; }
}
static uint64_t vram_stale(uint64_t va) {
  for (int i = 0; i < nal; i++)
    if (al[i].va == va) {
      if (!al[i].mem) return ~0ull;
      uint64_t k = 0;
      for (uint64_t j = 0; j < al[i].size; j++) k += al[i].mem[j] != 0;
      return k;
    }
  return ~0ull;
}
static int find(uint64_t va) { for (int i = 0; i < nal; i++) if (al[i].va == va) return i; return -1; }
static int freed(uint64_t va) { int i = find(va); return i >= 0 && al[i].freed; }
static int freed_busy(void) { int n = 0; for (int i = 0; i < nal; i++) n += al[i].freed_busy; return n; }
void tinynv_va_tag_set(const char *tag) { (void)tag; }


static int h_fail_lm;
static uint64_t lm_at, lm_stale;
uint64_t tinynv_local_memory_size(const tinynv_die_t *die, uint32_t slm_per_thread, uint64_t *bytes_per_tpc) {
  (void)die;
  *bytes_per_tpc = (uint64_t)slm_per_thread * 1536;
  return (uint64_t)slm_per_thread * 1536 * 48;
}
int tinynv_cmd_local_memory(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t bytes_per_tpc) {
  (void)bytes_per_tpc;
  if (h_fail_lm) { h_fail_lm = 0; return tinynv_fail("test: the local-memory method was refused (h_fail_lm)"); }
  lm_at = addr;
  lm_stale = h_vram ? vram_stale(addr) : 0;
  return take(c, 6);
}


static tinynv_qmd_program_t last_prog;
static uint64_t rel_va;
uint32_t tinynv_sass_version(uint32_t sm_version) { (void)sm_version; return 0x86; }
int tinynv_qmd_program(tinynv_qmd_t *q, const tinynv_qmd_program_t *p) { (void)q; last_prog = *p; return 0; }
int tinynv_qmd_launch(tinynv_qmd_t *q, const tinynv_qmd_launch_t *l) { (void)q; (void)l; return 0; }
int tinynv_qmd_chain(tinynv_qmd_t *prev, uint64_t next_qmd_addr, int prefetch) { (void)prev; (void)next_qmd_addr; (void)prefetch; return 0; }
uint32_t tinynv_qmd_cbuf0(uint32_t *out, uint32_t cap, int v3, uint64_t shared_window, uint64_t local_window,
                          const uint32_t grid[3], const uint32_t block[3]) {
  (void)v3; (void)shared_window; (void)local_window; (void)grid; (void)block;
  memset(out, 0, (size_t)cap * 4);
  return cap;
}
int tinynv_qmd_release(tinynv_qmd_t *q, uint64_t addr, uint64_t payload, int timestamp) {
  (void)q; (void)addr; (void)timestamp;
  pthread_mutex_lock(&h_mu);
  if (nplaced < 256) { placed[nplaced].va = rel_va; placed[nplaced++].value = payload; }
  pthread_mutex_unlock(&h_mu);
  return 0;
}


static size_t h_img_len = 256;
static int h_fail_reloc;
int tinynv_cubin_image(const tinynv_cubin_t *c, const char *kernel, int with_bytes, tinynv_image_t *out) {
  (void)c; (void)kernel; (void)with_bytes;
  memset(out, 0, sizeof *out);
  out->len = h_img_len;
  out->bytes = calloc(1, h_img_len);
  return out->bytes ? 0 : -1;
}
int tinynv_image_relocate(tinynv_image_t *im, uint64_t image_va) {
  (void)im; (void)image_va;
  if (h_fail_reloc) { h_fail_reloc = 0; return tinynv_fail("test: relocation refused (h_fail_reloc)"); }
  return 0;
}
void tinynv_image_free(tinynv_image_t *im) { free(im->bytes); memset(im, 0, sizeof *im); }

static tinynv_exec_t *life(void) {
  tinynv_exec_t *ex = fresh();
  ex->chain_max = 16;
  ex->graph_resident = 1;
  ex->tail_release = 1;
  ex->qmd_membar = TINYNV_QMD_MEMBAR_SYS;
  for (int i = 0; i < nal; i++) { free(al[i].mem); al[i].mem = NULL; }
  nal = 0; nfreed = 0; h_fail_alloc = h_fail_lm = h_fail_reloc = h_vram = 0; h_img_len = 256; rel_va = 0;
  memset(&last_prog, 0, sizeof last_prog);
  return ex;
}
static uint32_t one[3] = {1, 1, 1};
static tinynv_exec_module_t mod;
static tinynv_kernel_desc_t kd(void) {
  tinynv_kernel_desc_t k;
  memset(&k, 0, sizeof k);
  k.name = (char *)"k";
  k.text_size = 256;
  k.param_base = 0x160;
  k.param_size = 16;
  k.regs = 32;
  k.min_stack = 0;
  return k;
}


static int record_one(tinynv_exec_t *ex, tinynv_graph_rec_t **r) {
  *r = NULL;
  if (tinynv_exec_graph_begin(ex)) { printf("  graph_begin: %s\n", tinynv_last_error()); return -1; }
  tinynv_kernel_desc_t k = kd();
  uint8_t params[16] = {0};
  if (tinynv_exec_run(ex, &mod, &k, one, one, 0, params, sizeof params)) { printf("  record: %s\n", tinynv_last_error()); return -1; }
  rel_va = ex->rec->chains[0].head_va;
  return tinynv_exec_graph_end(ex, r);
}

static void arm_graph(void) {
  {
    tinynv_exec_t *ex = life();
    tinynv_graph_rec_t *r;
    CHECK(!record_one(ex, &r) && r, "graph control: %s", tinynv_last_error());
    if (r) {
      uint64_t va = r->mem.va;
      tinynv_exec_graph_free(ex, r);
      CHECK(ex->graph_pool_n == 1 && ex->graph_pool[0].mem.va == va, "graph control: the memory did not go back to the pool");
      CHECK(!freed_busy() && !ex->poisoned, "graph control: freed busy %d, poisoned %d", freed_busy(), ex->poisoned);
    }
  }
  {
    tinynv_exec_t *ex = life();
    CHECK(!tinynv_exec_ensure_local_memory(ex, 0x240), "graph first launch: local memory: %s", tinynv_last_error());
    h_retire = 1;
    h_fail_launch = 1;
    tinynv_graph_rec_t *r;
    uint64_t va = 0;
    int rc = record_one(ex, &r);
    for (int i = 0; i < nal; i++) if (al[i].size == (16u << 20) && !va) va = al[i].va;
    CHECK(rc == -1 && !r, "graph first launch: graph_end did not fail (rc %d)", rc);
    int owed = busy(0, 0);
    CHECK(!(ex->graph_pool_n && owed), "graph first launch: the recording went back to the pool while its copy was still in "
          "flight (pool %d)", ex->graph_pool_n);
    CHECK(!freed_busy(), "graph first launch: %d mappings freed while the engine still owed work", freed_busy());
    CHECK(owed || ex->graph_pool_n || freed(va), "graph first launch: nothing was owed (the arm proves nothing)");
    CHECK(ex->poisoned, "graph first launch: the exec is not poisoned after a recording it could not account for");
    h_retire_now();
  }
  {
    tinynv_exec_t *ex = life();
    tinynv_graph_rec_t *r;
    CHECK(!record_one(ex, &r) && r, "graph idle: record: %s", tinynv_last_error());
    if (r) {
      h_retire = 1;
      CHECK(!tinynv_exec_graph_launch(ex, r), "graph idle: replay: %s", tinynv_last_error());
      launch(ex, 0x7000);
      h_fail_submit = 1;
      tinynv_exec_graph_free(ex, r);
      CHECK(!(ex->graph_pool_n && busy(0, 0)), "graph idle: a failed drain still put the recording back in the pool "
            "while its replay was in flight");
      CHECK(!freed_busy(), "graph idle: %d mappings freed while the engine still owed work", freed_busy());
      CHECK(ex->poisoned, "graph idle: not poisoned");
      h_retire_now();
    }
  }
}

static void arm_slm(void) {
  {
    tinynv_exec_t *ex = life();
    CHECK(!tinynv_exec_ensure_local_memory(ex, 100), "slm control: %s", tinynv_last_error());
    CHECK(ex->slm_per_thread == 128 && ex->slm.size && lm_at == ex->slm.va, "slm control: %u per thread, at %#llx",
          ex->slm_per_thread, (unsigned long long)lm_at);
    int n = nal;
    CHECK(!tinynv_exec_ensure_local_memory(ex, 64) && nal == n, "slm control: grew for a smaller ask");
  }
  {
    tinynv_exec_t *ex = life();
    h_fail_alloc = 1;
    CHECK(tinynv_exec_ensure_local_memory(ex, 100) == -1, "slm alloc: a failed allocation succeeded");
    CHECK(ex->slm_per_thread == 0, "slm alloc: %u bytes per thread committed with no memory behind them", ex->slm_per_thread);
    int n = nal;
    int rc = tinynv_exec_ensure_local_memory(ex, 100);
    CHECK(rc == 0 && nal == n + 1, "slm alloc: the retry did not allocate (rc %d, %d allocations)", rc, nal - n);
  }
  {
    tinynv_exec_t *ex = life();
    CHECK(!tinynv_exec_ensure_local_memory(ex, 100), "slm cmd: first grow: %s", tinynv_last_error());
    uint64_t old = ex->slm.va;
    h_fail_lm = 1;
    CHECK(tinynv_exec_ensure_local_memory(ex, 200) == -1, "slm cmd: a refused local-memory method succeeded");
    CHECK(!freed(old), "slm cmd: the range the engine still points at was freed");
    CHECK(ex->slm_per_thread == 128, "slm cmd: %u per thread committed for a range the engine never got", ex->slm_per_thread);
    CHECK(ex->poisoned, "slm cmd: not poisoned, with the engine's local memory unknown");
  }
  {
    tinynv_exec_t *ex = life();
    int rc = tinynv_exec_ensure_local_memory(ex, 0xfffffff0u);
    CHECK(rc == -1, "slm wrap: 0xfffffff0 bytes a thread was accepted (now %u per thread)", ex->slm_per_thread);
    tinynv_kernel_desc_t k = kd();
    k.min_stack = 0xffffff00u;
    CHECK(!tinynv_exec_graph_begin(ex), "slm wrap: graph_begin: %s", tinynv_last_error());
    uint8_t params[16] = {0};
    rc = tinynv_exec_run(ex, &mod, &k, one, one, 0, params, sizeof params);
    CHECK(rc == -1, "slm wrap: a kernel whose stack wraps the local-memory ask was launched (%u per thread)", ex->slm_per_thread);
  }
}

static void arm_load(void) {
  static const uint8_t img[64];
  tinynv_cubin_t cb;
  memset(&cb, 0, sizeof cb);
  cb.img = img;
  cb.len = sizeof img;
  {
    tinynv_exec_t *ex = life();
    tinynv_exec_module_t m;
    CHECK(!tinynv_exec_load(ex, &cb, "k", &m) && m.mem.size && !freed(m.mem.va), "load control: %s", tinynv_last_error());
    tinynv_image_free(&m.layout);
  }
  {
    tinynv_exec_t *ex = life();
    tinynv_exec_module_t m;
    h_fail_reloc = 1;
    CHECK(tinynv_exec_load(ex, &cb, "k", &m) == -1, "load reloc: succeeded");
    CHECK(nal == 1 && al[0].freed && !al[0].freed_busy && !ex->poisoned, "load reloc: the image was not given back cleanly");
  }
  {
    tinynv_exec_t *ex = life();
    tinynv_exec_module_t m;
    h_retire = 1;
    h_fail_copy = 1;
    CHECK(tinynv_exec_load(ex, &cb, "k", &m) == -1, "load zero: succeeded");
    CHECK(!freed_busy(), "load zero: the image was unmapped while its upload was still to land (%d)", freed_busy());
    CHECK(ex->poisoned, "load zero: not poisoned");
    h_retire_now();
  }
}


static void arm_held(void) {
  tinynv_exec_t *ex = life();
  static uint32_t data[16] = {1, 2, 3};
  CHECK(!tinynv_exec_upload(ex, 0x5000, data, sizeof data), "held: upload: %s", tinynv_last_error());
  if (!ex->inline_pend_n) { CHECK(0, "held: the upload was not held, so the arm tests nothing"); return; }
  CHECK(!tinynv_exec_idle(ex), "held: idle: %s", tinynv_last_error());
  CHECK(ex->inline_pend_n == 0, "held: idle returned with %u uploads still held for a later batch", ex->inline_pend_n);
}


static void arm_putdown(void) {
  tinynv_exec_t *ex = life();
  ex->region[1].shadow = calloc(1, sizeof cmd_shadow);
  CHECK(!tinynv_exec_ensure_local_memory(ex, 100), "putdown: grow: %s", tinynv_last_error());
  h_retire = 1;
  launch(ex, 0x9000);
  CHECK(!tinynv_exec_flush(ex), "putdown: flush: %s", tinynv_last_error());
  ex->torn_down = 1;
  TEARDOWN(ex);
  CHECK(nfreed == 0, "putdown: the teardown gave back %d mappings (%d while the engine still owed work)", nfreed, freed_busy());
  h_retire_now();
}

static void arm_qmd(void) {
  uint8_t params[16] = {0};
  {
    tinynv_exec_t *ex = life();
    tinynv_kernel_desc_t k = kd();
    k.static_smem = 0x1000;
    CHECK(!tinynv_exec_graph_begin(ex), "smem: graph_begin: %s", tinynv_last_error());
    int rc = tinynv_exec_run(ex, &mod, &k, one, one, 0xfffff000u, params, sizeof params);
    CHECK(rc == -1, "smem: 0xfffff000 dynamic bytes were launched as a %u byte grant", last_prog.shmem);
  }
  {
    tinynv_exec_t *ex = life();
    tinynv_kernel_desc_t k = kd();
    memset(&mod, 0, sizeof mod);
    mod.layout.constbuf[0].used = 1;
    mod.layout.constbuf[0].size = 0x10000;
    CHECK(!tinynv_exec_graph_begin(ex), "cbuf0: graph_begin: %s", tinynv_last_error());
    CHECK(!tinynv_exec_run(ex, &mod, &k, one, one, 0, params, sizeof params), "cbuf0: run: %s", tinynv_last_error());
    uint64_t slot_bytes = ex->rec ? ex->rec->used - TINYNV_QMD_SLOT_BYTES : 0;
    CHECK(last_prog.constbuf_size[0] && last_prog.constbuf_size[0] <= slot_bytes,
          "cbuf0: bank 0 bound at %u bytes over a %llu byte slot", last_prog.constbuf_size[0], (unsigned long long)slot_bytes);
    memset(&mod, 0, sizeof mod);
  }
  {
    tinynv_exec_t *ex = life();
    tinynv_kernel_desc_t k = kd();
    static uint8_t big[0x10000];
    CHECK(!tinynv_exec_graph_begin(ex), "params: graph_begin: %s", tinynv_last_error());
    int rc = tinynv_exec_run(ex, &mod, &k, one, one, 0, big, sizeof big);
    CHECK(rc == -1, "params: %zu bytes of parameters at %#x were launched past the 64 KB bank", sizeof big, k.param_base);
  }
}

void tinynv_queue_state(tinynv_gpu_t *g, tinynv_queue_t *q, uint32_t *get, uint32_t *put, uint64_t *published) {
  (void)g; (void)q; *get = *put = 0; *published = 0;
}
uint64_t tinynv_ring_entry(uint64_t cmdbuf_va, uint32_t dwords) { return cmdbuf_va | dwords; }
uint64_t tinynv_ring_entry_read(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t slot) { (void)g; (void)q; (void)slot; return 0; }

#define LATE_BYTES 8192
static uint8_t late_seen[LATE_BYTES];
static void late_nap(void) { struct timespec ts = {0, 300 * 1000 * 1000}; nanosleep(&ts, NULL); }
static void *late_write(void *arg) { (void)arg; late_nap(); memset(stage_buf, 0xdd, LATE_BYTES); h_retire_now(); return NULL; }
static void *late_read(void *arg) { (void)arg; late_nap(); memcpy(late_seen, stage_buf, LATE_BYTES); h_retire_now(); return NULL; }
static int stage_is(int v) { for (int i = 0; i < LATE_BYTES; i++) if (stage_buf[i] != v) return 0; return 1; }
static int seen_is(int v) { for (int i = 0; i < LATE_BYTES; i++) if (late_seen[i] != v) return 0; return 1; }

static void upload_after(tinynv_exec_t *ex, const char *arm, void *(*late)(void *)) {
  static uint8_t up[LATE_BYTES];
  memset(up, 0x55, sizeof up);
  pthread_t t;
  pthread_create(&t, NULL, late, NULL);
  double t0 = tinynv_now_s();
  int rc = tinynv_exec_upload(ex, 0x800000, up, sizeof up);
  double took = tinynv_now_s() - t0;
  pthread_join(t, NULL);
  CHECK(rc == 0, "%s: the upload after the late work landed failed: %s", arm, tinynv_last_error());
  CHECK(took >= 0.25, "%s: the upload claimed stage 0 after %.3f s, while the timed-out work still owned it", arm, took);
}

static void arm_dlstage(void) {
  tinynv_exec_t *ex = life();
  h_retire = 1;
  static uint8_t out[LATE_BYTES];
  int rc = tinynv_exec_download(ex, out, 0x700000, sizeof out);
  CHECK(rc == -1 && !ex->poisoned, "dlstage: a download whose copy never landed returned %d (poisoned %d)", rc, ex->poisoned);
  upload_after(ex, "dlstage", late_write);
  CHECK(stage_is(0x55), "dlstage: stage 0 holds the late download's bytes where the upload's copy reads its own");
  h_retire_now();
}

static void arm_zerostage(void) {
  tinynv_exec_t *ex = life();
  h_retire = 1;
  int rc = tinynv_exec_zero(ex, 0x900000, LATE_BYTES);
  CHECK(rc == -1 && !ex->poisoned, "zerostage: a zero whose copy never landed returned %d (poisoned %d)", rc, ex->poisoned);
  upload_after(ex, "zerostage", late_read);
  CHECK(seen_is(0), "zerostage: the late zero's copy read the upload's bytes from stage 0, not zeros");
  h_retire_now();
}

#define FAN_VA 0x40000000ull
static uint8_t *fan_mem;
static uint64_t fan_bytes;
static int fan_ncopy, fan_from_stage, fan_bad, fan_fail_after;
static void fan_copy(uint64_t dst, uint64_t src, uint64_t n) {
  fan_ncopy++;
  if (fan_fail_after && fan_ncopy == fan_fail_after) h_fail_copy = 1;
  const tinynv_vmap_t *st = &cur->stage[0];
  const uint8_t *s;
  if (src >= st->va && src + n <= st->va + st->size) { s = (const uint8_t *)st->dma.va + (src - st->va); fan_from_stage++; }
  else if (src >= FAN_VA && src + n <= FAN_VA + fan_bytes) s = fan_mem + (src - FAN_VA);
  else { fan_bad++; return; }
  if (dst < FAN_VA || dst + n > FAN_VA + fan_bytes) { fan_bad++; return; }
  memmove(fan_mem + (dst - FAN_VA), s, n);
}
static tinynv_exec_t *fan_life(void) {
  tinynv_exec_t *ex = life();
  memset(fan_mem, 0x5c, fan_bytes);
  memset(ex->stage[0].dma.va, 0x77, ex->stage[0].size);
  fan_ncopy = fan_from_stage = fan_bad = fan_fail_after = 0;
  h_copy_mem = fan_copy;
  return ex;
}
static uint64_t fan_nonzero(void) { uint64_t n = 0; for (uint64_t i = 0; i < fan_bytes; i++) n += fan_mem[i] != 0; return n; }

static void arm_zerofan(void) {
  fan_bytes = 5ull * (sizeof stage_buf / 2) + 4096 + 256;
  fan_mem = malloc(fan_bytes);
  if (!fan_mem) { CHECK(0, "zerofan: no memory for the model"); return; }

  tinynv_exec_t *ex = fan_life();
  uint64_t chunk = ex->stage[0].size;
  int want = (int)(1 + (fan_bytes - chunk + chunk - 1) / chunk);
  int rc = tinynv_exec_zero(ex, FAN_VA, fan_bytes);
  CHECK(rc == 0, "zerofan: the zero failed: %s", tinynv_last_error());
  CHECK(fan_nonzero() == 0, "zerofan: %llu of %llu bytes still hold the earlier bytes", (unsigned long long)fan_nonzero(),
        (unsigned long long)fan_bytes);
  CHECK(fan_bad == 0, "zerofan: %d copies reached outside the stage and the buffer", fan_bad);
  CHECK(fan_ncopy == want, "zerofan: %d copies for %llu bytes in %llu byte chunks, %d expected", fan_ncopy,
        (unsigned long long)fan_bytes, (unsigned long long)chunk, want);
  CHECK(fan_from_stage == 1, "zerofan: %d of %d copies read host memory; only the first one should", fan_from_stage, fan_ncopy);
  CHECK(!ex->poisoned, "zerofan: the exec was poisoned by a good zero");

  ex = fan_life();
  h_fail_copy = 1;
  rc = tinynv_exec_zero(ex, FAN_VA, fan_bytes);
  CHECK(rc == -1, "zerofan: a zero whose first copy was refused returned %d", rc);
  CHECK(fan_ncopy == 0, "zerofan: after the first copy was refused, %d copies ran from memory never zeroed", fan_ncopy);

  ex = fan_life();
  fan_fail_after = 2;
  rc = tinynv_exec_zero(ex, FAN_VA, fan_bytes);
  CHECK(rc == -1, "zerofan: a zero whose third copy was refused returned %d", rc);
  CHECK(fan_ncopy == 2, "zerofan: %d copies ran after the third was refused", fan_ncopy - 2);

  h_copy_mem = NULL;
  free(fan_mem);
  fan_mem = NULL;
}

static void arm_freshzero(void) {
  tinynv_exec_t *ex = life();
  vram_on();
  uint64_t bytes = 5ull * (sizeof stage_buf / 2) + 4096 + 100;
  tinynv_vmap_t m;
  int rc = tinynv_exec_alloc_zeroed(ex, bytes, &m);
  CHECK(rc == 0 && m.size >= bytes, "freshzero: the allocation failed (rc %d): %s", rc, tinynv_last_error());
  if (!rc) {
    uint64_t k = vram_stale(m.va);
    CHECK(k == 0, "freshzero: %llu of %llu bytes of a fresh allocation still hold an earlier owner's bytes",
          (unsigned long long)k, (unsigned long long)m.size);
    CHECK(vram_bad == 0, "freshzero: %d copies reached outside the stage and the allocation", vram_bad);
    CHECK(!freed(m.va) && !ex->poisoned, "freshzero: freed %d, poisoned %d", freed(m.va), ex->poisoned);
    tinynv_vmap_free(&ex->g->mm, &m);
  }

  ex = life();
  vram_on();
  h_fail_copy = 1;
  rc = tinynv_exec_alloc_zeroed(ex, bytes, &m);
  CHECK(rc == TINYNV_EXEC_ALLOC_DIRTY && !m.size, "freshzero: a refused zero handed out %llu bytes (rc %d)",
        (unsigned long long)m.size, rc);
  CHECK(!freed_busy(), "freshzero: %d mappings freed while the engine still owed work", freed_busy());

  ex = life();
  h_fail_alloc = 1;
  rc = tinynv_exec_alloc_zeroed(ex, 4096, &m);
  CHECK(rc == TINYNV_EXEC_ALLOC_NOMEM && !m.size, "freshzero: out of video memory returned %d", rc);
  vram_off();
}

static void arm_slmzero(void) {
  tinynv_exec_t *ex = life();
  vram_on();
  CHECK(!tinynv_exec_ensure_local_memory(ex, 100), "slmzero: grow: %s", tinynv_last_error());
  uint64_t first = ex->slm.va, k = vram_stale(first);
  CHECK(ex->slm.size && lm_at == first, "slmzero: the engine was not pointed at the new range");
  CHECK(lm_stale == 0, "slmzero: the engine was pointed at local memory with %llu of its %llu bytes still an earlier "
        "owner's", (unsigned long long)lm_stale, (unsigned long long)ex->slm.size);
  CHECK(k == 0, "slmzero: %llu of %llu bytes of the new local memory hold an earlier owner's bytes",
        (unsigned long long)k, (unsigned long long)ex->slm.size);
  CHECK(!tinynv_exec_ensure_local_memory(ex, 200), "slmzero: second grow: %s", tinynv_last_error());
  CHECK(ex->slm.va != first && lm_at == ex->slm.va, "slmzero: the second grow did not move the engine");
  CHECK(lm_stale == 0, "slmzero: the grown local memory had %llu of its %llu bytes still an earlier owner's when the "
        "engine was pointed at it", (unsigned long long)lm_stale, (unsigned long long)ex->slm.size);
  CHECK(freed(first) && !freed_busy(), "slmzero: the old range was not given back cleanly (freed %d, busy %d)", freed(first),
        freed_busy());
  CHECK(vram_bad == 0 && !ex->poisoned, "slmzero: %d copies reached outside the model, poisoned %d", vram_bad, ex->poisoned);
  vram_off();
}

static void arm_zerowait(void) {
  tinynv_exec_t *ex = life();
  vram_on();
  h_retire = 1;
  tinynv_vmap_t m;
  int rc = tinynv_exec_alloc_zeroed(ex, 8192, &m);
  char e[512];
  snprintf(e, sizeof e, "%s", tinynv_last_error());
  uint64_t va = nal ? al[nal - 1].va : 0;
  CHECK(rc == TINYNV_EXEC_ALLOC_DIRTY && !m.size, "zerowait: a zero whose copies never landed handed out %llu bytes (rc %d)",
        (unsigned long long)m.size, rc);
  CHECK(!ex->poisoned, "zerowait: a wait that only ran out of time poisoned the exec");
  CHECK(strstr(e, "waits for every launch and copy") != NULL, "zerowait: the failure does not name its cause, the wait "
        "for the whole device: %s", e);
  CHECK(strstr(e, "freed by the next") != NULL, "zerowait: the failure does not say what becomes of the mapping: %s", e);
  CHECK(va && !freed(va) && !freed_busy(), "zerowait: the mapping was freed while its zero was still queued");
  h_retire = 0;
  h_retire_now();
  rc = tinynv_exec_alloc_zeroed(ex, 4096, &m);
  CHECK(rc == 0, "zerowait: an allocation once the engines caught up failed: %s", tinynv_last_error());
  CHECK(freed(va) && !freed_busy(), "zerowait: the failed zero's mapping was not freed once the gpu was idle again, so it "
        "is leaked");
  if (!rc) tinynv_vmap_free(&ex->g->mm, &m);

  CHECK(ex->nparked == 0, "zerowait: %d mappings still parked after an idle", ex->nparked);
  memset(ex->parked, 0, sizeof ex->parked);
  ex->nparked = TINYNV_EXEC_PARKED_MAX;
  h_retire = 1;
  rc = tinynv_exec_alloc_zeroed(ex, 8192, &m);
  snprintf(e, sizeof e, "%s", tinynv_last_error());
  va = nal ? al[nal - 1].va : 0;
  CHECK(rc == TINYNV_EXEC_ALLOC_DIRTY && !m.size, "zerowait full: handed out %llu bytes (rc %d)", (unsigned long long)m.size, rc);
  CHECK(strstr(e, "leaked until the process exits") != NULL, "zerowait full: a mapping that cannot be parked is not "
        "reported as leaked: %s", e);
  CHECK(ex->nparked == TINYNV_EXEC_PARKED_MAX, "zerowait full: %d parked, the list holds %d", ex->nparked,
        TINYNV_EXEC_PARKED_MAX);
  h_retire = 0;
  h_retire_now();
  rc = tinynv_exec_alloc_zeroed(ex, 4096, &m);
  CHECK(rc == 0 && ex->nparked == 0, "zerowait full: the next allocation failed or kept the list (%d): %s", ex->nparked,
        tinynv_last_error());
  CHECK(va && !freed(va) && !freed_busy(), "zerowait full: the leaked mapping was freed (%d) or a busy one was (%d)",
        freed(va), freed_busy());
  if (!rc) tinynv_vmap_free(&ex->g->mm, &m);
  vram_off();
}

static void arm_kstage(void) {
  tinynv_exec_t *ex = life();
  h_retire = 1;
  CHECK(!tinynv_exec_stage_claim(ex), "kstage: claim: %s", tinynv_last_error());
  launch(ex, 0xD000);
  int rc = tinynv_exec_stage_idle(ex);
  CHECK(rc == -1 && !ex->poisoned, "kstage: a drain whose kernel never finished returned %d (poisoned %d)", rc, ex->poisoned);
  pthread_t t;
  pthread_create(&t, NULL, late_write, NULL);
  double t0 = tinynv_now_s();
  rc = tinynv_exec_stage_claim(ex);
  double took = tinynv_now_s() - t0;
  if (!rc) memset(stage_buf, 0x77, LATE_BYTES);
  pthread_join(t, NULL);
  CHECK(rc == 0, "kstage: the claim after the late kernel finished failed: %s", tinynv_last_error());
  CHECK(took >= 0.25, "kstage: the claim returned after %.3f s, while the timed-out kernel still writes stage 0", took);
  CHECK(stage_is(0x77), "kstage: stage 0 holds the late kernel's bytes where the next claimant wrote its own");
  h_retire_now();
}

static void claim_after(tinynv_exec_t *ex, const char *arm, void *(*late)(void *)) {
  pthread_t t;
  pthread_create(&t, NULL, late, NULL);
  double t0 = tinynv_now_s();
  int rc = tinynv_exec_stage_claim(ex);
  double took = tinynv_now_s() - t0;
  if (!rc) memset(stage_buf, 0x77, LATE_BYTES);
  pthread_join(t, NULL);
  CHECK(rc == 0, "%s: the claim after the late work landed failed: %s", arm, tinynv_last_error());
  CHECK(took >= 0.25, "%s: the claim returned after %.3f s, while the timed-out work still owned stage 0", arm, took);
}

static void arm_syncdl(void) {
  tinynv_exec_t *ex = life();
  ex->sync = 1;
  h_retire = 1;
  static uint8_t out[LATE_BYTES];
  int rc = tinynv_exec_download(ex, out, 0x700000, sizeof out);
  CHECK(rc == -1 && !ex->poisoned, "syncdl: a download whose copy never landed returned %d (poisoned %d)", rc, ex->poisoned);
  claim_after(ex, "syncdl", late_write);
  CHECK(stage_is(0x77), "syncdl: stage 0 holds the late download's bytes where the next claimant wrote its own");
  h_retire_now();
}

static void arm_synczero(void) {
  tinynv_exec_t *ex = life();
  ex->sync = 1;
  h_retire = 1;
  int rc = tinynv_exec_zero(ex, 0x900000, LATE_BYTES);
  CHECK(rc == -1 && !ex->poisoned, "synczero: a zero whose copy never landed returned %d (poisoned %d)", rc, ex->poisoned);
  claim_after(ex, "synczero", late_read);
  CHECK(seen_is(0), "synczero: the late zero's copy read the next claimant's bytes from stage 0, not zeros");
  h_retire_now();
}

static void arm_syncup(void) {
  tinynv_exec_t *ex = life();
  ex->sync = 1;
  h_retire = 1;
  static uint8_t up[LATE_BYTES];
  memset(up, 0x55, sizeof up);
  int rc = tinynv_exec_upload(ex, 0x800000, up, sizeof up);
  CHECK(rc == -1 && !ex->poisoned, "syncup: an upload whose copy never landed returned %d (poisoned %d)", rc, ex->poisoned);
  claim_after(ex, "syncup", late_read);
  CHECK(seen_is(0x55), "syncup: the late upload's copy read the next claimant's bytes from stage 0, not its own");
  h_retire_now();
}

static void arm_pace(void) {
  tinynv_exec_t *ex = life();
  ex->graph_pace = 1;
  static tinynv_graph_rec_t r;
  static uint8_t heads[3][TINYNV_QMD_BYTES];
  memset(&r, 0, sizeof r);
  r.sealed = 1;
  r.nchains = 3;
  for (int k = 0; k < r.nchains; k++) {
    r.chains[k].head_va = 0xE00000ull + 0x1000ull * (uint64_t)k;
    r.chains[k].tail_va = r.chains[k].head_va;
    r.chains[k].head_host = heads[k];
    r.chains[k].n = 1;
  }
  double t0 = tinynv_now_s();
  int rc = tinynv_exec_graph_launch(ex, &r);
  CHECK(rc == -1 && tinynv_now_s() - t0 >= 1.5, "pace: a replay whose first chain never released returned %d", rc);
  CHECK(ex->defer_ring == 0, "pace: the pacing timeout left defer_ring set, so later batches go unannounced");
  CHECK(ex->poisoned, "pace: the replay was left half sent and the exec is not poisoned");
  CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1 && strstr(tinynv_last_error(), "poisoned"),
        "pace: a copy after the half-sent replay is not refused: %s", tinynv_last_error());
}

int main(int argc, char **argv) {
  const char *only = argc > 1 ? argv[1] : NULL;
#define ARM(name) if (!only || !strcmp(only, name))
#define NAMED(name) if (only && !strcmp(only, name))
  ARM("graph") arm_graph();
  ARM("slm") arm_slm();
  ARM("load") arm_load();
  ARM("qmd") arm_qmd();
  ARM("putdown") arm_putdown();
  ARM("held") arm_held();
  ARM("zerofan") arm_zerofan();
  ARM("freshzero") arm_freshzero();
  ARM("slmzero") arm_slmzero();
  NAMED("pace") arm_pace();
  NAMED("dlstage") arm_dlstage();
  NAMED("zerostage") arm_zerostage();
  NAMED("kstage") arm_kstage();
  NAMED("syncdl") arm_syncdl();
  NAMED("synczero") arm_synczero();
  NAMED("syncup") arm_syncup();
  NAMED("zerowait") arm_zerowait();
  printf(fails ? "%d of %d checks failed\n" : "exec lifetimes: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
