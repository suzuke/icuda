// shim/test/mock_tinynv.c - a recording stand-in for libicuda's driver API (libicuda/include/tinynv.h), for the shim's
// tests. New file (no macuda origin).
// Why not the null device: there, device pointers are host pointers and a NULL stream means "host", which hides exactly
// the shim bugs that matter (audit E/F cross-cut "The null device hides the bugs that matter most"). Here:
//   - device memory is a PROT_NONE address window: host code that dereferences a device pointer faults, and the driver
//     calls work on per-allocation shadow storage, so htod / dtoh / dtod / memset move real bytes;
//   - a stream, event, module or device the mock did not hand out is refused (and counted), never followed; a NULL device
//     aborts, as libicuda's dereference of it would crash;
//   - every call that does work is recorded (mock_rec) with its stream, direction, kernel name, geometry and parameters.
// Modes, read once at tinynv_init from MOCK_MODE (comma-separated): "null" (device_cc answers NODEV, the null device),
// "initfail" (tinynv_init fails), "graph" (graph_begin records, as TINYNV_GRAPH_RESIDENT=1 does), "slow" (init and
// module_load sleep, to widen races). A kernel whose name contains "refuse" is refused (TINYNV_ERR_LAUNCH); one with
// "driverfail" fails as a dead queue would (TINYNV_ERR_DRIVER), and so is one whose name contains $MOCK_REFUSE (read per
// launch). mock_fail_next_sync() makes the next sync fail.
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "tinynv.h"
#include "mock_tinynv.h"

#define MAGIC_DEV 0x6d446576u
#define MAGIC_STREAM 0x6d537472u
#define MAGIC_MOD 0x6d4d6f64u
#define MAGIC_KERN 0x6d4b726eu
#define MAGIC_EVENT 0x6d457674u
#define MAGIC_GRAPH 0x6d477270u
struct tinynv_device { uint32_t magic; };
struct tinynv_stream { uint32_t magic; int legacy, recording, id; };
struct tinynv_module { uint32_t magic; int nnames; char **names; };   // names: the cubin's .text.<kernel> sections
struct tinynv_kernel { uint32_t magic; char name[256]; };
struct tinynv_event { uint32_t magic; };
struct tinynv_graph { uint32_t magic; int n; };

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct tinynv_device g_dev = { MAGIC_DEV };
static int g_mode_null, g_mode_initfail, g_mode_graph, g_mode_slow, g_fail_next_sync;
static _Atomic int g_init_calls, g_module_loads, g_event_destroys, g_bad;
static char g_err[256] = "";

// live objects, by pointer
#define MAXOBJ 4096
static void *g_objs[MAXOBJ]; static int g_nobjs;
static void obj_add(void *p) { if (g_nobjs < MAXOBJ) g_objs[g_nobjs++] = p; }
static int obj_has(const void *p, uint32_t magic) {
  if (!p) return 0;
  for (int i = 0; i < g_nobjs; i++) if (g_objs[i] == p) return *(const uint32_t *)p == magic;
  return 0;
}
static void obj_del(void *p) { for (int i = 0; i < g_nobjs; i++) if (g_objs[i] == p) { g_objs[i] = g_objs[--g_nobjs]; return; } }
static tinynv_status_t bad(const char *what) {
  atomic_fetch_add(&g_bad, 1);
  snprintf(g_err, sizeof g_err, "mock: %s", what);
  return TINYNV_ERR_INVALID;
}

// device memory: a PROT_NONE window, bump-allocated; each allocation has its own shadow
#define WINDOW ((size_t)16 << 30)
static uintptr_t g_win, g_next;
typedef struct { uintptr_t base; size_t size, asked; unsigned char *shadow; } dmem_t;   // size: rounded; asked: as given
#define MAXMEM 4096
static dmem_t g_mem[MAXMEM]; static int g_nmem;
static unsigned char *shadow_of(tinynv_devptr_t p, size_t n) {
  for (int i = 0; i < g_nmem; i++)
    if (p >= g_mem[i].base && p - g_mem[i].base < g_mem[i].size && n <= g_mem[i].size - (p - g_mem[i].base)) return g_mem[i].shadow + (p - g_mem[i].base);
  return NULL;
}

#define MAXREC (1 << 17)
static mock_rec_t g_rec[MAXREC]; static int g_nrec;
static mock_rec_t *rec(int kind, tinynv_stream_t s) {
  if (g_nrec == MAXREC) { fprintf(stderr, "mock: more than %d records; a test that counts them would miscount\n", MAXREC); abort(); }
  mock_rec_t *r = &g_rec[g_nrec++];
  memset(r, 0, sizeof *r);
  r->kind = kind; r->stream = s;
  return r;
}

static void need_dev(tinynv_device_t d) { if (d != &g_dev) { fprintf(stderr, "mock: NULL or unknown device handle %p (libicuda would crash)\n", (void *)d); abort(); } }

const char *tinynv_last_error(void) { return g_err; }
const char *tinynv_build_id(void) { return "mock"; }
const char *tinynv_status_str(tinynv_status_t s) {
  static const char *n[] = { "OK", "NODEV", "OOM", "LAUNCH", "INVALID", "DRIVER", "UNSUPPORTED" };
  return (unsigned)s < 7 ? n[s] : "?";
}
tinynv_status_t tinynv_init(void) {
  atomic_fetch_add(&g_init_calls, 1);
  const char *m = getenv("MOCK_MODE");
  pthread_mutex_lock(&g_lock);
  g_mode_null = m && strstr(m, "null"); g_mode_initfail = m && strstr(m, "initfail");
  g_mode_graph = m && strstr(m, "graph"); g_mode_slow = m && strstr(m, "slow");
  if (!g_win) {
    void *w = mmap(NULL, WINDOW, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (w == MAP_FAILED) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_OOM; }
    g_win = g_next = (uintptr_t)w;
  }
  pthread_mutex_unlock(&g_lock);
  if (g_mode_slow) usleep(20000);
  if (g_mode_initfail) { snprintf(g_err, sizeof g_err, "mock: init refused (MOCK_MODE=initfail)"); return TINYNV_ERR_NODEV; }
  return TINYNV_OK;
}
int tinynv_device_count(void) { return g_mode_initfail ? 0 : 1; }
tinynv_status_t tinynv_device_get(tinynv_device_t *out, int ordinal) {
  if (g_mode_initfail || ordinal) return TINYNV_ERR_NODEV;
  *out = &g_dev;
  return TINYNV_OK;
}
tinynv_status_t tinynv_device_cc(tinynv_device_t d, unsigned *cc) {
  need_dev(d);
  if (g_mode_null) return TINYNV_ERR_NODEV;
  const char *e = getenv("MOCK_CC");
  *cc = e ? (unsigned)atoi(e) : 120;
  return TINYNV_OK;
}
tinynv_status_t tinynv_device_props(tinynv_device_t d, tinynv_device_props_t *p) {
  need_dev(d);
  memset(p, 0, sizeof *p);
  if (g_mode_null) { snprintf(p->name, sizeof p->name, "tinynv-null"); return TINYNV_OK; }
  snprintf(p->name, sizeof p->name, "mock RTX 5090");
  p->cc_major = 12; p->cc_minor = 0; p->sm_count = 170; p->warp_size = 32; p->total_mem = (size_t)32 << 30;
  p->max_threads_per_block = 1024; p->max_shared_per_block = 48 * 1024; p->max_shared_per_sm = 100 * 1024;
  return TINYNV_OK;
}
tinynv_status_t tinynv_mem_info(tinynv_device_t d, uint64_t *fr, uint64_t *tot) {
  need_dev(d);
  *fr = *tot = WINDOW;
  return TINYNV_OK;
}

// The kernel names a cubin carries, as libicuda's reader lists them (PROGBITS sections named .text.<kernel>): the
// shim's own reader, moved here when the shim began asking the driver (tinynv_module_kernel_name). -1 on a malformed
// ELF. Not every image the tests load is an ELF; those carry no names.
static uint16_t r16(const unsigned char *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t r32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t r64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static int cubin_kernels(const void *cubin, size_t len, char ***names_out) {
  const unsigned char *e = cubin;
  *names_out = NULL;
  if (len < 64 || memcmp(e, "\x7f" "ELF", 4) || e[4] != 2 || e[5] != 1) return -1;
  uint64_t shoff = r64(e + 0x28), shend;
  uint16_t shnum = r16(e + 0x3c), shstrndx = r16(e + 0x3e);
  if (!shnum) return 0;
  if (r16(e + 0x3a) != 64 || shstrndx >= shnum || __builtin_mul_overflow((uint64_t)shnum, 64, &shend) ||
      __builtin_add_overflow(shend, shoff, &shend) || shend > len) return -1;
  const unsigned char *strsh = e + shoff + (uint64_t)shstrndx * 64;
  uint64_t stroff = r64(strsh + 24), strsz = r64(strsh + 32), strend;
  if (__builtin_add_overflow(stroff, strsz, &strend) || strend > len || !strsz) return -1;
  const char *strtab = (const char *)e + stroff;
  char **names = calloc(shnum, sizeof(char *));
  if (!names) return -1;
  int n = 0;
  for (uint16_t i = 0; i < shnum; i++) {
    const unsigned char *sh = e + shoff + (uint64_t)i * 64;
    uint32_t name = r32(sh), type = r32(sh + 4);
    if (type != 1 /* SHT_PROGBITS */ || name >= strsz) continue;
    const char *s = strtab + name;
    if (!memchr(s, 0, strsz - name) || strncmp(s, ".text.", 6) || !s[6]) continue;
    if (!(names[n] = strdup(s + 6))) break;
    n++;
  }
  *names_out = names;
  return n;
}
#ifdef TINYNV_HAS_SHIM_API   // test-shim-red builds this file against macuda's tinynv.h, which has none of these
int tinynv_module_kernel_count(tinynv_module_t m) {
  pthread_mutex_lock(&g_lock); int ok = obj_has(m, MAGIC_MOD); pthread_mutex_unlock(&g_lock);
  if (!ok) { bad("module_kernel_count: unknown module"); return 0; }
  return m->nnames;
}
const char *tinynv_module_kernel_name(tinynv_module_t m, int i) {
  pthread_mutex_lock(&g_lock); int ok = obj_has(m, MAGIC_MOD); pthread_mutex_unlock(&g_lock);
  if (!ok) { bad("module_kernel_name: unknown module"); return NULL; }
  return i >= 0 && i < m->nnames ? m->names[i] : NULL;
}
int tinynv_sm_fits(unsigned sm, unsigned cc) { return sm && cc && sm / 10 == cc / 10 && sm % 10 <= cc % 10; }
#endif

tinynv_status_t tinynv_module_load(tinynv_device_t d, const void *cubin, size_t len, tinynv_module_t *out) {
  need_dev(d);
  if (g_mode_slow) usleep(20000);
  atomic_fetch_add(&g_module_loads, 1);
  if (!cubin || len < 4) return bad("module_load: no image");
  struct tinynv_module *m = calloc(1, sizeof *m);
  if (!m) return TINYNV_ERR_OOM;
  m->magic = MAGIC_MOD;
  m->nnames = cubin_kernels(cubin, len, &m->names);
  if (m->nnames < 0) m->nnames = 0;
  pthread_mutex_lock(&g_lock); obj_add(m); pthread_mutex_unlock(&g_lock);
  *out = m;
  return TINYNV_OK;
}
tinynv_status_t tinynv_module_unload(tinynv_module_t m) {
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(m, MAGIC_MOD);
  if (ok) obj_del(m);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("module_unload: unknown module");
  for (int i = 0; i < m->nnames; i++) free(m->names[i]);
  free(m->names);
  free(m);
  return TINYNV_OK;
}
// every name is a kernel, except those containing "missing"
tinynv_status_t tinynv_get_kernel(tinynv_module_t m, const char *name, tinynv_kernel_t *out) {
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(m, MAGIC_MOD);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("get_kernel: unknown module");
  if (!name || strstr(name, "missing")) return TINYNV_ERR_INVALID;
  struct tinynv_kernel *k = calloc(1, sizeof *k);
  if (!k) return TINYNV_ERR_OOM;
  k->magic = MAGIC_KERN;
  snprintf(k->name, sizeof k->name, "%s", name);
  pthread_mutex_lock(&g_lock); obj_add(k); pthread_mutex_unlock(&g_lock);
  *out = k;
  return TINYNV_OK;
}
// two parameters: an 8-byte one at 0 and a 4-byte one at 8
tinynv_status_t tinynv_kernel_info(tinynv_kernel_t k, tinynv_kernel_info_t *o) {
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(k, MAGIC_KERN);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("kernel_info: unknown kernel");
  memset(o, 0, sizeof *o);
  o->num_params = 2; o->params[0].offset = 0; o->params[0].size = 8; o->params[1].offset = 8; o->params[1].size = 4;
  o->regs = 32; o->max_threads = 1024; o->attr_reported = 0x2c; o->ptx_version = 120;
  return TINYNV_OK;
}

tinynv_status_t tinynv_malloc(tinynv_device_t d, size_t n, tinynv_devptr_t *out) {
  need_dev(d);
  if (n > ((size_t)12 << 30)) { snprintf(g_err, sizeof g_err, "mock: out of device memory"); return TINYNV_ERR_OOM; }
  size_t sz = (n + 255) & ~(size_t)255;
  if (!sz) sz = 256;
  pthread_mutex_lock(&g_lock);
  if (g_nmem == MAXMEM || g_next + sz > g_win + WINDOW) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_OOM; }
  void *sh = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (sh == MAP_FAILED) { pthread_mutex_unlock(&g_lock); return TINYNV_ERR_OOM; }
  g_mem[g_nmem++] = (dmem_t){ g_next, sz, n ? n : 1, sh };
  *out = g_next;
  g_next += sz + 4096;   // a gap, so a range that runs off one allocation never lands in the next
  pthread_mutex_unlock(&g_lock);
  return TINYNV_OK;
}
static _Atomic int g_lost;   // the lost latch: mock_set_lost() sets it, as libicuda latches it once
#ifdef TINYNV_HAS_SHIM_API
// as libicuda answers (tinynv.h): by the size asked for, not the rounded one
tinynv_ptr_kind_t tinynv_ptr_kind(tinynv_device_t d, const void *ptr, size_t n) {
  uintptr_t p = (uintptr_t)ptr, end;
  if (!n) n = 1;
  if (__builtin_add_overflow(p, n, &end)) return TINYNV_PTR_BAD;
  if (!d) return TINYNV_PTR_HOST;
  need_dev(d);
  tinynv_ptr_kind_t kind = TINYNV_PTR_HOST;
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < g_nmem; i++) {
    uintptr_t b = g_mem[i].base, sz = g_mem[i].asked;
    if (p >= b && p - b < sz) { kind = end - b <= sz ? TINYNV_PTR_DEVICE : TINYNV_PTR_BAD; break; }
    if (b > p && b < end) kind = TINYNV_PTR_BAD;
  }
  pthread_mutex_unlock(&g_lock);
  return kind;
}
tinynv_lost_t tinynv_device_lost(tinynv_device_t d) {
  if (!d) return TINYNV_LOST_NONE;
  need_dev(d);
  return (tinynv_lost_t)atomic_load(&g_lost);
}
#endif
void mock_set_lost(int kind) { atomic_store(&g_lost, kind); }

tinynv_status_t tinynv_free(tinynv_device_t d, tinynv_devptr_t p) {
  need_dev(d);
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < g_nmem; i++)
    if (g_mem[i].base == p) {
      munmap(g_mem[i].shadow, g_mem[i].size);
      g_mem[i] = g_mem[--g_nmem];
      pthread_mutex_unlock(&g_lock);
      return TINYNV_OK;
    }
  pthread_mutex_unlock(&g_lock);
  return bad("free: not an allocation");
}
tinynv_status_t tinynv_host_alloc(tinynv_device_t d, size_t n, void **out) {
  need_dev(d);
  if (n > ((size_t)1 << 32)) return TINYNV_ERR_INVALID;
  return posix_memalign(out, 4096, n ? n : 1) ? TINYNV_ERR_OOM : TINYNV_OK;
}
tinynv_status_t tinynv_host_free(tinynv_device_t d, void *p) { need_dev(d); free(p); return TINYNV_OK; }

static int stream_ok(tinynv_stream_t s) { return obj_has(s, MAGIC_STREAM); }
tinynv_status_t tinynv_stream_create(tinynv_device_t d, tinynv_stream_t *out) {
  need_dev(d);
  struct tinynv_stream *s = calloc(1, sizeof *s);
  if (!s) return TINYNV_ERR_OOM;
  s->magic = MAGIC_STREAM;
  pthread_mutex_lock(&g_lock);
  static int ids;
  s->id = ++ids;
  obj_add(s);
  pthread_mutex_unlock(&g_lock);
  *out = s;
  return TINYNV_OK;
}
tinynv_status_t tinynv_stream_destroy(tinynv_stream_t s) {
  pthread_mutex_lock(&g_lock);
  int ok = stream_ok(s);
  if (ok) obj_del(s);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("stream_destroy: unknown stream");
  free(s);
  return TINYNV_OK;
}
void tinynv_stream_set_legacy(tinynv_stream_t s, int legacy) {
  pthread_mutex_lock(&g_lock);
  if (stream_ok(s)) s->legacy = legacy;
  pthread_mutex_unlock(&g_lock);
}
tinynv_status_t tinynv_stream_sync(tinynv_stream_t s) {
  pthread_mutex_lock(&g_lock);
  int ok = stream_ok(s), fail = g_fail_next_sync;
  g_fail_next_sync = 0;
  if (ok) rec(MOCK_SYNC, s);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("stream_sync: unknown stream");
  if (fail) { snprintf(g_err, sizeof g_err, "mock: the queue died (mock_fail_next_sync)"); return TINYNV_ERR_DRIVER; }
  return TINYNV_OK;
}
int tinynv_stream_needs_wait(tinynv_stream_t s) { (void)s; return 1; }
tinynv_status_t tinynv_stream_flush(tinynv_stream_t s) { return tinynv_stream_sync(s); }
tinynv_status_t tinynv_set_download_kernel(tinynv_device_t d, tinynv_kernel_t k, unsigned b, unsigned t) { need_dev(d); (void)k; (void)b; (void)t; return TINYNV_OK; }
tinynv_status_t tinynv_set_keepalive_kernel(tinynv_device_t d, tinynv_kernel_t k) { need_dev(d); (void)k; return TINYNV_OK; }

// copies: both ends checked; a device end must lie inside one allocation, a host end must not be in the window
static int in_window(const void *p) { return (uintptr_t)p >= g_win && (uintptr_t)p < g_win + WINDOW; }
static tinynv_status_t copy(int kind, tinynv_stream_t s, void *dst, const void *src, size_t n, int value) {
  pthread_mutex_lock(&g_lock);
  tinynv_status_t st = TINYNV_OK;
  unsigned char *d = NULL; const unsigned char *sp = NULL;
  if (!stream_ok(s)) st = bad("copy: unknown stream");
  else {
    switch (kind) {
      case MOCK_H2D: d = shadow_of((uintptr_t)dst, n); sp = in_window(src) ? NULL : src; break;
      case MOCK_D2H: d = in_window(dst) ? NULL : dst; sp = shadow_of((uintptr_t)src, n); break;
      case MOCK_D2D: d = shadow_of((uintptr_t)dst, n); sp = shadow_of((uintptr_t)src, n); break;
      case MOCK_SET: d = shadow_of((uintptr_t)dst, n); sp = (const unsigned char *)1; break;
    }
    if (!d || !sp) st = bad("copy: an end is not where its direction says (host-as-device or device-as-host)");
  }
  if (st == TINYNV_OK) {
    mock_rec_t *r = rec(kind, s);
    if (r) { r->dst = dst; r->src = src; r->n = n; }
    if (kind == MOCK_SET) memset(d, value, n);
    else memmove(d, sp, n);
  }
  pthread_mutex_unlock(&g_lock);
  return st;
}
tinynv_status_t tinynv_memcpy_htod(tinynv_stream_t s, tinynv_devptr_t dst, const void *src, size_t n) { return copy(MOCK_H2D, s, (void *)(uintptr_t)dst, src, n, 0); }
tinynv_status_t tinynv_memcpy_dtoh(tinynv_stream_t s, void *dst, tinynv_devptr_t src, size_t n) { return copy(MOCK_D2H, s, dst, (const void *)(uintptr_t)src, n, 0); }
tinynv_status_t tinynv_memcpy_dtod(tinynv_stream_t s, tinynv_devptr_t dst, tinynv_devptr_t src, size_t n) { return copy(MOCK_D2D, s, (void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n, 0); }
tinynv_status_t tinynv_memset(tinynv_stream_t s, tinynv_devptr_t dst, int v, size_t n) { return copy(MOCK_SET, s, (void *)(uintptr_t)dst, NULL, n, v); }

tinynv_status_t tinynv_launch(tinynv_stream_t s, tinynv_kernel_t k, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by,
                              unsigned bz, unsigned dyn, const void *params, size_t plen) {
  const char *refuse = getenv("MOCK_REFUSE");
  pthread_mutex_lock(&g_lock);
  tinynv_status_t st = TINYNV_OK;
  if (!stream_ok(s)) st = bad("launch: unknown stream");
  else if (!obj_has(k, MAGIC_KERN)) st = bad("launch: unknown kernel");
  else if (strstr(k->name, "refuse")) { snprintf(g_err, sizeof g_err, "mock: launch of %s refused", k->name); st = TINYNV_ERR_LAUNCH; }
  else if (refuse && *refuse && strstr(k->name, refuse)) { snprintf(g_err, sizeof g_err, "mock: launch of %s refused (MOCK_REFUSE)", k->name); st = TINYNV_ERR_LAUNCH; }
  else if (strstr(k->name, "driverfail")) { snprintf(g_err, sizeof g_err, "mock: the queue died under %s", k->name); st = TINYNV_ERR_DRIVER; }
  if (st == TINYNV_OK) {
    mock_rec_t *r = rec(s->recording ? MOCK_LAUNCH_RECORDED : MOCK_LAUNCH, s);
    if (r) {
      snprintf(r->name, sizeof r->name, "%s", k->name);
      r->g[0] = gx; r->g[1] = gy; r->g[2] = gz; r->b[0] = bx; r->b[1] = by; r->b[2] = bz; r->dyn = dyn; r->n = plen;
      if (params) memcpy(r->params, params, plen < sizeof r->params ? plen : sizeof r->params);
    }
  }
  pthread_mutex_unlock(&g_lock);
  return st;
}

tinynv_status_t tinynv_graph_begin(tinynv_stream_t s) {
  pthread_mutex_lock(&g_lock);
  tinynv_status_t st = !stream_ok(s) ? bad("graph_begin: unknown stream") : !g_mode_graph ? TINYNV_ERR_UNSUPPORTED : s->recording ? TINYNV_ERR_INVALID : TINYNV_OK;
  if (st == TINYNV_OK) s->recording = 1;
  pthread_mutex_unlock(&g_lock);
  return st;
}
tinynv_status_t tinynv_graph_end(tinynv_stream_t s, tinynv_graph_t *out) {
  pthread_mutex_lock(&g_lock);
  tinynv_status_t st = !stream_ok(s) ? bad("graph_end: unknown stream") : !s->recording ? TINYNV_ERR_INVALID : TINYNV_OK;
  if (st == TINYNV_OK) {
    s->recording = 0;
    struct tinynv_graph *g = calloc(1, sizeof *g);
    if (g) { g->magic = MAGIC_GRAPH; obj_add(g); }
    *out = g;
    if (!g) st = TINYNV_ERR_OOM;
  }
  pthread_mutex_unlock(&g_lock);
  return st;
}
tinynv_status_t tinynv_graph_launch(tinynv_stream_t s, tinynv_graph_t g) {
  pthread_mutex_lock(&g_lock);
  tinynv_status_t st = !stream_ok(s) || !obj_has(g, MAGIC_GRAPH) ? bad("graph_launch: unknown stream or graph") : TINYNV_OK;
  if (st == TINYNV_OK) rec(MOCK_GRAPH_LAUNCH, s);
  pthread_mutex_unlock(&g_lock);
  return st;
}
void tinynv_graph_free(tinynv_stream_t s, tinynv_graph_t g) {
  (void)s;
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(g, MAGIC_GRAPH);
  if (ok) obj_del(g);
  pthread_mutex_unlock(&g_lock);
  if (ok) free(g);
  else bad("graph_free: unknown graph");
}

tinynv_status_t tinynv_event_create(tinynv_device_t d, tinynv_event_t *out) {
  need_dev(d);
  struct tinynv_event *e = calloc(1, sizeof *e);
  if (!e) return TINYNV_ERR_OOM;
  e->magic = MAGIC_EVENT;
  pthread_mutex_lock(&g_lock); obj_add(e); pthread_mutex_unlock(&g_lock);
  *out = e;
  return TINYNV_OK;
}
static tinynv_status_t event_ok(tinynv_event_t e) {
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(e, MAGIC_EVENT);
  pthread_mutex_unlock(&g_lock);
  return ok ? TINYNV_OK : bad("unknown event");
}
tinynv_status_t tinynv_event_record(tinynv_event_t e, tinynv_stream_t s) {
  pthread_mutex_lock(&g_lock);
  int ok = stream_ok(s);
  pthread_mutex_unlock(&g_lock);
  return ok ? event_ok(e) : bad("event_record: unknown stream");
}
tinynv_status_t tinynv_event_sync(tinynv_event_t e) { return event_ok(e); }
tinynv_status_t tinynv_event_query(tinynv_event_t e, int *c) { *c = 1; return event_ok(e); }
tinynv_status_t tinynv_event_destroy(tinynv_event_t e) {
  pthread_mutex_lock(&g_lock);
  int ok = obj_has(e, MAGIC_EVENT);
  if (ok) obj_del(e);
  pthread_mutex_unlock(&g_lock);
  if (!ok) return bad("event_destroy: unknown event");
  atomic_fetch_add(&g_event_destroys, 1);
  free(e);
  return TINYNV_OK;
}
tinynv_status_t tinynv_event_elapsed(float *ms, tinynv_event_t a, tinynv_event_t b) { (void)ms; (void)a; (void)b; return TINYNV_ERR_UNSUPPORTED; }
tinynv_status_t tinynv_stream_wait_event(tinynv_stream_t s, tinynv_event_t e) {
  pthread_mutex_lock(&g_lock);
  int ok = stream_ok(s);
  pthread_mutex_unlock(&g_lock);
  return ok ? event_ok(e) : bad("stream_wait_event: unknown stream");
}
tinynv_status_t tinynv_get_global(tinynv_module_t m, const char *name, tinynv_devptr_t *addr, size_t *size) {
  (void)m; (void)name; (void)addr; (void)size;
  return TINYNV_ERR_UNSUPPORTED;
}
int tinynv_device_copy_route(tinynv_device_t d, unsigned *t, unsigned *r) { (void)d; (void)t; (void)r; return 0; }

// --- what the tests read ---
int mock_nrec(void) { pthread_mutex_lock(&g_lock); int n = g_nrec; pthread_mutex_unlock(&g_lock); return n; }
mock_rec_t mock_rec(int i) { pthread_mutex_lock(&g_lock); mock_rec_t r = g_rec[i]; pthread_mutex_unlock(&g_lock); return r; }
int mock_count(int kind, int from) {
  int n = 0;
  pthread_mutex_lock(&g_lock);
  for (int i = from; i < g_nrec; i++) n += kind < 0 ? g_rec[i].kind != MOCK_SYNC : g_rec[i].kind == kind;
  pthread_mutex_unlock(&g_lock);
  return n;
}
int mock_bad(void) { return atomic_load(&g_bad); }
int mock_init_calls(void) { return atomic_load(&g_init_calls); }
int mock_module_loads(void) { return atomic_load(&g_module_loads); }
int mock_event_destroys(void) { return atomic_load(&g_event_destroys); }
int mock_stream_is_legacy(tinynv_stream_t s) { pthread_mutex_lock(&g_lock); int r = stream_ok(s) && s->legacy; pthread_mutex_unlock(&g_lock); return r; }
int mock_any_recording(void) {
  int r = 0;
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < g_nobjs; i++) if (*(uint32_t *)g_objs[i] == MAGIC_STREAM && ((struct tinynv_stream *)g_objs[i])->recording) r = 1;
  pthread_mutex_unlock(&g_lock);
  return r;
}
void mock_fail_next_sync(void) { pthread_mutex_lock(&g_lock); g_fail_next_sync = 1; pthread_mutex_unlock(&g_lock); }
int mock_is_device(const void *p) { return in_window(p); }
// the shadow bytes behind a device range, for checking what a copy wrote; NULL when it is not one
const void *mock_shadow(const void *p, size_t n) { pthread_mutex_lock(&g_lock); const void *r = shadow_of((uintptr_t)p, n); pthread_mutex_unlock(&g_lock); return r; }
