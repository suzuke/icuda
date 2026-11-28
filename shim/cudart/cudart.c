// Origin: macuda cuda-shim/libtinycudart/cudart.c @ 4dfe821.
#include <ctype.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "icudart.h"


void icudart_log(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char buf[1024];
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  fprintf(stderr, "[icudart] %s\n", buf);
}
static int env_is(const char *name, char c) { const char *v = getenv(name); return v && v[0] == c && !v[1]; }
static _Atomic int g_trace = -1, g_stats = -1;
int icudart_trace_on(void) {
  int t = atomic_load(&g_trace);
  if (t < 0) { t = env_is("TINYCUDART_TRACE", '1'); atomic_store(&g_trace, t); }
  return t;
}
static int stats_on(void) {
  int t = atomic_load(&g_stats);
  if (t < 0) { t = env_is("TINYCUDART_STATS", '1'); atomic_store(&g_stats, t); }
  return t;
}
static _Atomic unsigned long long g_launches, g_copies, g_syncs, g_bytes[4];
void icudart_count_launch(void) { atomic_fetch_add_explicit(&g_launches, 1, memory_order_relaxed); }
void icudart_count_sync(void) { atomic_fetch_add_explicit(&g_syncs, 1, memory_order_relaxed); }
void icudart_count_copy(int kind, unsigned long long n) {
  atomic_fetch_add_explicit(&g_copies, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_bytes[kind >= 1 && kind <= 3 ? kind : 0], n, memory_order_relaxed);
}
static void at_exit(void) {
  icudart_graph_stats();
  if (!stats_on()) return;
  fprintf(stderr, "[icudart] stats: %llu launches, %llu copies/fills (h2d %.1f MB, d2h %.1f MB, d2d %.1f MB, other %.1f MB), %llu synchronisations\n",
          (unsigned long long)g_launches, (unsigned long long)g_copies, g_bytes[1] / 1048576.0, g_bytes[2] / 1048576.0,
          g_bytes[3] / 1048576.0, g_bytes[0] / 1048576.0, (unsigned long long)g_syncs);
}


static _Thread_local cudaError_t t_last = cudaSuccess;
static _Atomic int g_sticky = cudaSuccess;
static tinynv_device_t g_dev;

cudaError_t icudart_err(cudaError_t e) {
  if (e != cudaSuccess) t_last = e;
  return e;
}
cudaError_t icudart_sticky(void) { return (cudaError_t)atomic_load(&g_sticky); }
void icudart_set_sticky(cudaError_t e, const char *why) {
  int want = cudaSuccess;
  if (atomic_compare_exchange_strong(&g_sticky, &want, (int)e))
    icudart_log("%s: the device is in an unknown state; every later CUDA call returns %d (%s)", why, (int)e, cudaGetErrorString(e));
}
cudaError_t icudart_status(tinynv_status_t st, int exec, const char *what) {
  cudaError_t e;
  switch (st) {
    case TINYNV_OK: return cudaSuccess;
    case TINYNV_ERR_NODEV: e = cudaErrorNoDevice; break;
    case TINYNV_ERR_OOM: e = cudaErrorMemoryAllocation; break;
    case TINYNV_ERR_LAUNCH: e = cudaErrorLaunchOutOfResources; break;
    case TINYNV_ERR_INVALID: e = cudaErrorInvalidValue; break;
    case TINYNV_ERR_UNSUPPORTED: e = cudaErrorNotSupported; break;
    case TINYNV_ERR_DRIVER: default: e = exec ? cudaErrorLaunchFailure : cudaErrorUnknown; break;
  }


  tinynv_lost_t lost = tinynv_device_lost(g_dev);
  if (lost != TINYNV_LOST_NONE) e = cudaErrorLaunchFailure;

  icudart_log("%s failed: %s (%s)%s", what, tinynv_status_str(st), tinynv_last_error(), lost != TINYNV_LOST_NONE ? " - the device is lost" : "");
  if (e == cudaErrorLaunchFailure) icudart_set_sticky(e, what);
  return icudart_err(e);
}


static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static cudaError_t g_init_err = cudaErrorInitializationError;
static unsigned g_cc;
static int g_null;
static icudart_stream_t g_legacy = { ICUDART_STREAM_MAGIC, NULL, cudaStreamDefault, 1, 0, NULL };

unsigned icudart_card_cc(void) { return g_cc; }
tinynv_device_t icudart_dev(void) { return icudart_init() == cudaSuccess ? g_dev : NULL; }
icudart_stream_t *icudart_legacy_stream(void) { return &g_legacy; }
int icudart_is_null_device(void) { return icudart_init() == cudaSuccess && g_null; }


extern unsigned char icudart_cubin_copy1d[], icudart_cubin_keepalive[];
extern unsigned int icudart_cubin_copy1d_len, icudart_cubin_keepalive_len;

int icudart_internal_cubin(const char *what, const unsigned char *blob, size_t len, const void **cubin, size_t *n) {
  unsigned imgs = 0;
  int r = icudart_pick_image(blob, len, g_cc, cubin, n, &imgs);
  if (r) icudart_log("%s: none of its %u images runs on this card (compute %u.%u)", what, imgs, g_cc / 10, g_cc % 10);
  return r;
}

static void lend_kernel(const char *what, const unsigned char *blob, unsigned len, const char *kname, int download) {
  const void *c; size_t n; tinynv_module_t mod = NULL; tinynv_kernel_t k = NULL;
  if (icudart_internal_cubin(what, blob, len, &c, &n) || tinynv_module_load(g_dev, c, n, &mod) != TINYNV_OK ||
      tinynv_get_kernel(mod, kname, &k) != TINYNV_OK ||
      (download ? tinynv_set_download_kernel(g_dev, k, 256, 16) : tinynv_set_keepalive_kernel(g_dev, k)) != TINYNV_OK)
    icudart_log("the %s kernel was not registered (%s): %s", what, tinynv_last_error(),
                download ? "downloads stay on the copy engine" : "TINYNV_KEEPALIVE would do nothing");
}

static void init_once(void) {
  tinynv_status_t st;
  if ((st = tinynv_init()) != TINYNV_OK || (st = tinynv_device_get(&g_dev, 0)) != TINYNV_OK) {
    icudart_log("driver init failed: %s (%s): reporting no CUDA device", tinynv_status_str(st), tinynv_last_error());
    g_dev = NULL; g_init_err = cudaErrorNoDevice; return;
  }
  st = tinynv_device_cc(g_dev, &g_cc);
  if (st == TINYNV_ERR_NODEV) {


    if (!env_is("ICUDA_NULL_DEVICE", '1')) {
      icudart_log("no GPU: the driver opened its null device (no TINYNV_SOCKET), which computes nothing; reporting no "
                  "CUDA device. ICUDA_NULL_DEVICE=1 runs on it anyway (tests)");
      g_dev = NULL; g_init_err = cudaErrorNoDevice; return;
    }
    g_null = 1;

    g_cc = env_is("TINYCUDART_NULL_PROFILE", '0') ? 0 : 120;
    icudart_log("ICUDA_NULL_DEVICE=1: running on the null device; launches are reported, not executed");
  } else if (st != TINYNV_OK) {
    icudart_log("the card's architecture could not be read (%s): a binary built for several cards cannot choose its code", tinynv_last_error());
    g_cc = 0;
  }
  if ((st = tinynv_stream_create(g_dev, &g_legacy.nv)) != TINYNV_OK) {
    icudart_log("the default stream could not be made: %s (%s): reporting no CUDA device", tinynv_status_str(st), tinynv_last_error());
    g_dev = NULL; g_init_err = cudaErrorNoDevice; return;
  }


  tinynv_stream_set_legacy(g_legacy.nv, 1);
  icudart_hostpool_init(g_dev);
  lend_kernel("copy1d", icudart_cubin_copy1d, icudart_cubin_copy1d_len, "tinycudart_copy1d", 1);
  lend_kernel("keep-alive", icudart_cubin_keepalive, icudart_cubin_keepalive_len, "tinynv_keepalive", 0);
  icudart_log("libicuda build %s", tinynv_build_id());
  atexit(at_exit);
  g_init_err = cudaSuccess;
}
cudaError_t icudart_init(void) {
  pthread_once(&g_once, init_once);
  return g_init_err;
}
cudaError_t icudart_enter(void) {
  cudaError_t e = icudart_init();
  if (e == cudaSuccess) e = icudart_sticky();
  return icudart_err(e);
}
cudaError_t icudart_unsupported(const char *api, const char *why) {

  static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
  static const char *said[64]; static int nsaid;
  int first = 1;
  pthread_mutex_lock(&lk);
  for (int i = 0; i < nsaid; i++) if (said[i] == api || !strcmp(said[i], api)) first = 0;
  if (first && nsaid < 64) said[nsaid++] = api;
  pthread_mutex_unlock(&lk);
  if (first) icudart_log("%s is not supported by iCuda%s%s; returning cudaErrorNotSupported", api, why ? ": " : "", why ? why : "");
  return icudart_err(cudaErrorNotSupported);
}


int icudart_ptr_kind(const void *ptr, size_t n) { return (int)tinynv_ptr_kind(g_dev, ptr, n); }
cudaError_t icudart_dev_alloc(size_t n, void **out) {
  *out = NULL;
  tinynv_devptr_t d = 0;
  tinynv_status_t st = tinynv_malloc(g_dev, n, &d);
  if (st != TINYNV_OK || !d) return icudart_status(st != TINYNV_OK ? st : TINYNV_ERR_OOM, 0, "cudaMalloc");
  *out = (void *)(uintptr_t)d;
  return cudaSuccess;
}
cudaError_t icudart_dev_free(void *ptr) {
  if (tinynv_ptr_kind(g_dev, ptr, 1) != TINYNV_PTR_DEVICE) {
    icudart_log("cudaFree(%p): not the start of a device allocation", ptr);
    return icudart_err(cudaErrorInvalidValue);
  }
  return icudart_status(tinynv_free(g_dev, (tinynv_devptr_t)(uintptr_t)ptr), 0, "cudaFree");
}


extern char *icudart_demangle(const char *mangled);


static char *canon(const char *mangled) {
  char *d = icudart_demangle(mangled);
  if (!d) return NULL;
  char *out = malloc(strlen(d) + 1);
  if (!out) { free(d); return NULL; }
  char *o = out; const char *p = d;
  while (*p) {
    if (!strncmp(p, "_INTERNAL_", 10)) {
      const char *q = p; while (*q && (isalnum((unsigned char)*q) || *q == '_')) q++;
      if (q[0] == ':' && q[1] == ':') { p = q + 2; continue; }
    }
    if (!strncmp(p, "long long", 9)) { memcpy(o, "long", 4); o += 4; p += 9; continue; }
    if (isdigit((unsigned char)*p)) {
      while (isdigit((unsigned char)*p)) *o++ = *p++;
      if (p[0] == 'u') *o++ = *p++;
      if (p[0] == 'l' && p[1] == 'l' && !isalnum((unsigned char)p[2]) && p[2] != '_') { *o++ = 'l'; p += 2; }
      continue;
    }
    *o++ = *p++;
  }
  *o = 0;
  free(d);
  return out;
}


typedef struct { tinynv_module_t mod; int kernels, resolved, renamed, matched, nnames; const char **names; char **canon; } fatbin_handle_t;
static _Atomic int g_modules, g_kernels_total, g_resolved_total;


typedef struct { const void *hostfun; tinynv_kernel_t k; char *name; fatbin_handle_t *h; } func_t;
typedef struct { const void *host; fatbin_handle_t *h; char *name; size_t size; } var_t;
static pthread_mutex_t g_vlock = PTHREAD_MUTEX_INITIALIZER;
static var_t *g_vars; static size_t g_nvars, g_vcap;
static pthread_rwlock_t g_flock = PTHREAD_RWLOCK_INITIALIZER;
static func_t *g_funcs; static size_t g_fcap, g_nfuncs;
static size_t fslot(const void *p, size_t cap) { uintptr_t x = (uintptr_t)p; x ^= x >> 17; x *= 0x9E3779B97F4A7C15ull; x ^= x >> 29; return (size_t)x & (cap - 1); }
static func_t *flookup(const void *p) {
  if (!g_fcap) return NULL;
  for (size_t i = fslot(p, g_fcap);; i = (i + 1) & (g_fcap - 1)) {
    if (!g_funcs[i].hostfun) return NULL;
    if (g_funcs[i].hostfun == p) return &g_funcs[i];
  }
}

static int finsert(const void *p, tinynv_kernel_t k, char *name, fatbin_handle_t *h) {
  func_t *f = flookup(p);
  if (f) { free(f->name); f->k = k; f->name = name; f->h = h; return 0; }
  if ((g_nfuncs + 1) * 2 > g_fcap) {
    size_t ncap = g_fcap ? g_fcap * 2 : 16384;
    func_t *nf = calloc(ncap, sizeof(func_t));
    if (!nf) return -1;
    for (size_t i = 0; i < g_fcap; i++) if (g_funcs[i].hostfun) {
      size_t j = fslot(g_funcs[i].hostfun, ncap);
      while (nf[j].hostfun) j = (j + 1) & (ncap - 1);
      nf[j] = g_funcs[i];
    }
    free(g_funcs); g_funcs = nf; g_fcap = ncap;
  }
  size_t i = fslot(p, g_fcap);
  while (g_funcs[i].hostfun) i = (i + 1) & (g_fcap - 1);
  g_funcs[i] = (func_t){ p, k, name, h };
  g_nfuncs++;
  return 0;
}
tinynv_kernel_t icudart_kernel_for(const void *hostfun, const char **name) {
  pthread_rwlock_rdlock(&g_flock);
  func_t *f = flookup(hostfun);
  tinynv_kernel_t k = f ? f->k : NULL;
  if (name) *name = f && f->name ? f->name : "(never registered)";
  pthread_rwlock_unlock(&g_flock);
  return k;
}
static int quiet(void) { return !env_is("TINYCUDART_VERBOSE", '1'); }

void **__cudaRegisterFatBinary(void *fatCubin) {
  fatbin_handle_t *h = calloc(1, sizeof(*h));
  if (!h) { icudart_log("__cudaRegisterFatBinary: out of memory; its kernels will not launch"); return NULL; }
  if (icudart_init() != cudaSuccess) return (void **)h;
  const void *cubin; size_t len; unsigned imgs = 0;
  int x = icudart_extract_cubin(fatCubin, g_cc, &cubin, &len, &imgs);
  if (x == -2) { icudart_log("fatbin: none of its %u images runs on this card (compute %u.%u)", imgs, g_cc / 10, g_cc % 10); return (void **)h; }
  if (x != 0) { icudart_log("fatbin %p: no device image in it; its kernels will not launch", fatCubin); return (void **)h; }
  if (tinynv_module_load(g_dev, cubin, len, &h->mod) != TINYNV_OK) {
    icudart_log("module load failed (%zu byte cubin): %s", len, tinynv_last_error());
    h->mod = NULL;
    return (void **)h;
  }
  atomic_fetch_add(&g_modules, 1);
  if (!quiet()) icudart_log("loaded module: cubin %zu bytes", len);
  h->nnames = tinynv_module_kernel_count(h->mod);
  if (h->nnames < 0) h->nnames = 0;
  if (h->nnames && (!(h->names = calloc((size_t)h->nnames, sizeof(char *))) || !(h->canon = calloc((size_t)h->nnames, sizeof(char *))))) {
    free(h->names); h->names = NULL; h->nnames = 0;
  }
  for (int i = 0; i < h->nnames; i++) { h->names[i] = tinynv_module_kernel_name(h->mod, i); h->canon[i] = h->names[i] ? canon(h->names[i]) : NULL; }
  return (void **)h;
}
void __cudaRegisterFatBinaryEnd(void **hh) {
  fatbin_handle_t *h = (fatbin_handle_t *)hh;
  if (!h) return;
  if (!quiet() || h->resolved < h->kernels)
    icudart_log("module: %d kernels registered, %d resolved (%d via internal-linkage rename, %d by demangled match)%s",
                h->kernels, h->resolved, h->renamed, h->matched, h->resolved < h->kernels ? " -- unresolved ones fail at launch" : "");
}
void __cudaUnregisterFatBinary(void **hh) {
  fatbin_handle_t *h = (fatbin_handle_t *)hh;
  if (!h) return;

  pthread_rwlock_wrlock(&g_flock);
  for (size_t i = 0; i < g_fcap; i++) if (g_funcs[i].hostfun && g_funcs[i].h == h) { g_funcs[i].k = NULL; g_funcs[i].h = NULL; }
  pthread_rwlock_unlock(&g_flock);
  pthread_mutex_lock(&g_vlock);
  for (size_t i = g_nvars; i-- > 0;) if (g_vars[i].h == h) { free(g_vars[i].name); g_vars[i] = g_vars[--g_nvars]; }
  pthread_mutex_unlock(&g_vlock);
  for (int i = 0; h->canon && i < h->nnames; i++) free(h->canon[i]);
  free(h->canon);
  free(h->names);
  if (h->mod) tinynv_module_unload(h->mod);
  free(h);
}


static tinynv_kernel_t resolve(fatbin_handle_t *h, const char *name, int *how) {
  tinynv_kernel_t k = NULL;
  *how = 0;
  if (tinynv_get_kernel(h->mod, name, &k) == TINYNV_OK && k) return k;
  if (!strncmp(name, "_ZL", 3)) {
    size_t n = strlen(name);
    char *alt = malloc(n);
    if (alt) {
      memcpy(alt, "_Z", 2); memcpy(alt + 2, name + 3, n - 2);
      k = NULL;
      int ok = tinynv_get_kernel(h->mod, alt, &k) == TINYNV_OK && k;
      free(alt);
      if (ok) { *how = 1; return k; }
    }
  }
  char *c = canon(name);
  if (!c) return NULL;
  int hit = -1, hits = 0;
  for (int i = 0; i < h->nnames; i++) if (h->canon[i] && !strcmp(h->canon[i], c)) { if (hit < 0) hit = i; hits++; }
  free(c);
  if (hits > 1) { icudart_log("kernel '%s' matches %d kernels in its module by demangled name; refusing to guess", name, hits); return NULL; }
  k = NULL;
  if (hit >= 0 && tinynv_get_kernel(h->mod, h->names[hit], &k) == TINYNV_OK && k) { *how = 2; return k; }
  return NULL;
}
void __cudaRegisterFunction(void **hh, const char *hostFun, char *devFun, const char *name, int tl, void *a, void *b,
                            void *c, void *d, int *e) {
  (void)devFun; (void)tl; (void)a; (void)b; (void)c; (void)d; (void)e;
  fatbin_handle_t *h = (fatbin_handle_t *)hh;
  int how = 0;
  tinynv_kernel_t k = h && h->mod && name ? resolve(h, name, &how) : NULL;
  if (h) { h->kernels++; if (k) { h->resolved++; h->renamed += how == 1; h->matched += how == 2; } }
  atomic_fetch_add(&g_kernels_total, 1);
  if (k) atomic_fetch_add(&g_resolved_total, 1);
  if (!k && !quiet()) icudart_log("kernel '%s' not in its module (fails only if launched)", name ? name : "(null)");
  char *nm = strdup(name ? name : "(unnamed)");
  pthread_rwlock_wrlock(&g_flock);
  int rc = nm ? finsert(hostFun, k, nm, h) : -1;
  pthread_rwlock_unlock(&g_flock);
  if (rc) { free(nm); icudart_log("kernel '%s': out of memory registering it; it will not launch", name ? name : "(null)"); }
}


void __cudaRegisterVar(void **hh, char *hv, char *dv, const char *n, int ext, size_t s, int c, int g) {
  (void)n; (void)ext; (void)c; (void)g;
  fatbin_handle_t *h = (fatbin_handle_t *)hh;
  if (!h || !h->mod || !hv || !dv) {
    if (!quiet()) icudart_log("__cudaRegisterVar(%s): no loaded module to find it in; copies to or from it fail", dv ? dv : "?");
    return;
  }
  char *nm = strdup(dv);
  pthread_mutex_lock(&g_vlock);
  if (nm && g_nvars == g_vcap) {
    size_t cap = g_vcap ? g_vcap * 2 : 16;
    var_t *a = realloc(g_vars, cap * sizeof(*a));
    if (a) { g_vars = a; g_vcap = cap; }
  }
  int ok = nm && g_nvars < g_vcap;
  if (ok) g_vars[g_nvars++] = (var_t){ hv, h, nm, s };
  pthread_mutex_unlock(&g_vlock);
  if (!ok) { free(nm); icudart_log("__cudaRegisterVar(%s): out of memory registering it; copies to or from it fail", dv); }
}

static const char *static_name(const char *n) {
  if (strncmp(n, "_ZL", 3) || n[3] < '1' || n[3] > '9') return NULL;
  char *end;
  unsigned long len = strtoul(n + 3, &end, 10);
  return strlen(end) == len ? end : NULL;
}
cudaError_t icudart_symbol(const void *sym, uint64_t *base, size_t *size) {
  pthread_mutex_lock(&g_vlock);
  const var_t *v = NULL;
  for (size_t i = g_nvars; i-- > 0 && !v;) if (g_vars[i].host == sym) v = &g_vars[i];
  if (!v) {
    pthread_mutex_unlock(&g_vlock);
    icudart_log("symbol %p is not a registered __device__ or __constant__ variable", sym);
    return icudart_err(cudaErrorInvalidSymbol);
  }
  char name[128];
  snprintf(name, sizeof name, "%s", v->name);
  size_t want = v->size;
  tinynv_devptr_t a = 0;
  size_t got = 0;
  tinynv_status_t st = tinynv_get_global(v->h->mod, v->name, &a, &got);
  const char *bare = static_name(v->name);
  if (st == TINYNV_ERR_INVALID && bare) st = tinynv_get_global(v->h->mod, bare, &a, &got);
  pthread_mutex_unlock(&g_vlock);
  if (st == TINYNV_ERR_INVALID) {
    icudart_log("symbol '%s': %s", name, tinynv_last_error());
    return icudart_err(cudaErrorInvalidSymbol);
  }
  if (st != TINYNV_OK) return icudart_status(st, 0, "symbol lookup");
  if (got != want) {
    icudart_log("symbol '%s' is %zu bytes on the device and %zu on the host; refused", name, got, want);
    return icudart_err(cudaErrorInvalidSymbol);
  }
  *base = a;
  *size = got;
  return cudaSuccess;
}


cudaError_t icudart_check_geometry(icudart_dim3 g, icudart_dim3 b) {
  unsigned long long threads = (unsigned long long)b.x * b.y * b.z;
  if (!g.x || !g.y || !g.z || g.x > 2147483647u || g.y > 65535 || g.z > 65535 || !threads || threads > 1024 ||
      b.x > 1024 || b.y > 1024 || b.z > 64) {
    icudart_log("launch refused: grid (%u,%u,%u) block (%u,%u,%u) is outside the device's limits", g.x, g.y, g.z, b.x, b.y, b.z);
    return icudart_err(cudaErrorInvalidConfiguration);
  }
  return cudaSuccess;
}
cudaError_t icudart_launch_now(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g, icudart_dim3 b,
                               unsigned dyn, const void *params, size_t plen) {
  icudart_count_launch();
  tinynv_status_t st = tinynv_launch(s->nv, k, g.x, g.y, g.z, b.x, b.y, b.z, dyn, params, plen);
  if (st == TINYNV_OK) return cudaSuccess;
  char what[256];
  snprintf(what, sizeof what, "launch of %.160s grid=(%u,%u,%u) block=(%u,%u,%u) smem=%u", name, g.x, g.y, g.z, b.x, b.y, b.z, dyn);
  return icudart_status(st, st != TINYNV_ERR_LAUNCH && st != TINYNV_ERR_INVALID, what);
}
cudaError_t icudart_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g, icudart_dim3 b,
                           unsigned dyn, const void *params, size_t plen, const char *detail) {
  cudaError_t e = icudart_check_geometry(g, b);
  if (e) return e;

  if (detail) ICUDART_TRACE("launch %s grid=(%u,%u,%u) block=(%u,%u,%u) %s", name, g.x, g.y, g.z, b.x, b.y, b.z, detail);
  else ICUDART_TRACE("launch %s grid=(%u,%u,%u) block=(%u,%u,%u) smem=%u params=%zu", name, g.x, g.y, g.z, b.x, b.y, b.z, dyn, plen);
  if (icudart_capturing(s)) return icudart_capture_launch(s, k, name, g, b, dyn, params, plen);
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  return icudart_launch_now(s, k, name, g, b, dyn, params, plen);
}


#define PARAM_MAX 32764
#define CFG_DEPTH 8
typedef struct { dim3 grid, block; size_t shmem; cudaStream_t stream; size_t len, hiwater; int bad; } cfg_t;
typedef struct { int depth; cfg_t cfg[CFG_DEPTH]; unsigned char *params[CFG_DEPTH]; } launch_tls_t;
static _Thread_local launch_tls_t *t_launch;
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_launch_key;
static void launch_tls_free(void *p) {
  launch_tls_t *t = p;
  for (int i = 0; i < CFG_DEPTH; i++) free(t->params[i]);
  free(t);
}
static void make_key(void) { pthread_key_create(&g_launch_key, launch_tls_free); }
static launch_tls_t *launch_tls(void) {
  if (!t_launch) {
    pthread_once(&g_key_once, make_key);
    if (!(t_launch = calloc(1, sizeof(*t_launch)))) return NULL;
    pthread_setspecific(g_launch_key, t_launch);
  }
  return t_launch;
}

cudaError_t cudaConfigureCall(dim3 grid, dim3 block, size_t sh, cudaStream_t stream) {
  launch_tls_t *t = launch_tls();
  if (!t) return icudart_err(cudaErrorMemoryAllocation);
  if (t->depth == CFG_DEPTH) { icudart_log("cudaConfigureCall: more than %d configurations pending on this thread", CFG_DEPTH); return icudart_err(cudaErrorInvalidValue); }
  int d = t->depth++;
  cfg_t *c = &t->cfg[d];
  size_t hi = c->hiwater;
  *c = (cfg_t){ grid, block, sh, stream, 0, 0, 0 };
  if (!t->params[d] && !(t->params[d] = calloc(1, PARAM_MAX))) c->bad = 1;
  else memset(t->params[d], 0, hi);
  return cudaSuccess;
}
cudaError_t cudaSetupArgument(const void *arg, size_t size, size_t offset) {
  launch_tls_t *t = t_launch;
  if (!t || !t->depth) return icudart_err(cudaErrorMissingConfiguration);
  int d = t->depth - 1;
  cfg_t *c = &t->cfg[d];
  if (c->bad || !arg || size > PARAM_MAX || offset > PARAM_MAX - size) {
    if (!c->bad) icudart_log("cudaSetupArgument: %zu bytes at offset %zu do not fit the %d-byte parameter block; the launch will be refused", size, offset, PARAM_MAX);
    c->bad = 1;
    return icudart_err(cudaErrorInvalidValue);
  }
  memcpy(t->params[d] + offset, arg, size);
  if (offset + size > c->len) c->len = offset + size;
  if (c->len > c->hiwater) c->hiwater = c->len;
  return cudaSuccess;
}
cudaError_t cudaLaunch(const void *func) {
  launch_tls_t *t = t_launch;
  if (!t || !t->depth) return icudart_err(cudaErrorMissingConfiguration);
  int d = --t->depth;
  cfg_t c = t->cfg[d];
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (c.bad) return icudart_err(cudaErrorInvalidValue);
  const char *name;
  tinynv_kernel_t k = icudart_kernel_for(func, &name);
  if (!k) {
    icudart_log("cudaLaunch: kernel '%s' (%p) has no device code in this process", name, func);
    return icudart_err(cudaErrorInvalidDeviceFunction);
  }
  icudart_stream_t *s;
  if ((e = icudart_stream(c.stream, &s))) return e;
  if (c.shmem > 0xffffffffu) return icudart_err(cudaErrorInvalidValue);
  return icudart_launch(s, k, name, (icudart_dim3){ c.grid.x, c.grid.y, c.grid.z }, (icudart_dim3){ c.block.x, c.block.y, c.block.z },
                        (unsigned)c.shmem, t->params[d], c.len, NULL);
}


cudaError_t cudaMalloc(void **p, size_t sz) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!p) return icudart_err(cudaErrorInvalidValue);
  *p = NULL;
  if ((e = icudart_capture_unsafe("cudaMalloc"))) return e;
  if (!sz) return cudaSuccess;
  e = icudart_dev_alloc(sz, p);
  ICUDART_TRACE("malloc %zu -> %p", sz, *p);
  return e;
}
cudaError_t cudaFree(void *p) {
  cudaError_t e = icudart_enter();
  if (e || !p) return e;
  if ((e = icudart_capture_unsafe("cudaFree"))) return e;
  ICUDART_TRACE("free %p", p);
  return icudart_dev_free(p);
}
cudaError_t cudaMemcpy(void *dst, const void *src, size_t n, enum cudaMemcpyKind kind) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if ((e = icudart_capture_unsafe("cudaMemcpy"))) return e;
  icudart_count_sync();
  return icudart_memcpy(icudart_legacy_stream(), dst, src, n, (int)kind, 1);
}
cudaError_t cudaDeviceSynchronize(void) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if ((e = icudart_capture_sync(NULL, 1))) return e;
  icudart_count_sync();
  return icudart_sync(NULL);
}


cudaError_t cudaMallocHost(void **p, size_t n) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!p) return icudart_err(cudaErrorInvalidValue);
  *p = NULL;
  if ((e = icudart_capture_unsafe("cudaMallocHost"))) return e;
  return icudart_host_alloc(n, p) == 0 ? cudaSuccess : icudart_err(cudaErrorMemoryAllocation);
}
cudaError_t cudaHostAlloc(void **p, size_t n, unsigned flags) {
  if (flags & ~(unsigned)(cudaHostAllocPortable | cudaHostAllocMapped | cudaHostAllocWriteCombined)) return icudart_err(cudaErrorInvalidValue);

  if (flags & cudaHostAllocMapped) return icudart_unsupported("cudaHostAlloc(cudaHostAllocMapped)", "no mapped host memory (cudaDevAttrCanMapHostMemory is 0)");
  return cudaMallocHost(p, n);
}
cudaError_t cudaFreeHost(void *p) {
  cudaError_t e = icudart_enter();
  if (e || !p) return e;
  if ((e = icudart_capture_unsafe("cudaFreeHost"))) return e;
  return icudart_host_free(p) == 0 ? cudaSuccess : icudart_err(cudaErrorInvalidValue);
}
cudaError_t cudaHostRegister(void *p, size_t n, unsigned flags) {
  (void)p; (void)n; (void)flags;
  cudaError_t e = icudart_enter();
  return e ? e : icudart_unsupported("cudaHostRegister", "host memory is pinned only through cudaMallocHost (ggml falls back to unpinned)");
}

cudaError_t cudaHostUnregister(void *p) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  return icudart_err(p ? cudaErrorHostMemoryNotRegistered : cudaErrorInvalidValue);
}
cudaError_t cudaHostGetDevicePointer(void **d, void *h, unsigned flags) {
  (void)d; (void)h; (void)flags;
  cudaError_t e = icudart_enter();
  return e ? e : icudart_unsupported("cudaHostGetDevicePointer", "no mapped host memory (cudaDevAttrCanMapHostMemory is 0)");
}


cudaError_t cudaGetDeviceCount(int *n) {
  if (!n) return icudart_err(cudaErrorInvalidValue);
  cudaError_t e = icudart_init();
  *n = e == cudaSuccess ? 1 : 0;
  static _Atomic int said;
  if (e == cudaSuccess && !atomic_exchange(&said, 1))
    icudart_log("%d modules loaded, %d kernels registered, %d resolved", (int)g_modules, (int)g_kernels_total, (int)g_resolved_total);
  return icudart_err(e);
}
cudaError_t cudaSetDevice(int d) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  return d == 0 ? cudaSuccess : icudart_err(cudaErrorInvalidDevice);
}
cudaError_t cudaGetDevice(int *d) {
  if (!d) return icudart_err(cudaErrorInvalidValue);
  cudaError_t e = icudart_enter();
  if (e) return e;
  *d = 0;
  return cudaSuccess;
}
cudaError_t cudaGetLastError(void) {
  cudaError_t s = icudart_sticky();
  if (s) return s;
  cudaError_t e = t_last;
  t_last = cudaSuccess;
  return e;
}
cudaError_t cudaPeekAtLastError(void) {
  cudaError_t s = icudart_sticky();
  return s ? s : t_last;
}
const char *cudaGetErrorString(cudaError_t e) {
  switch (e) {
    case cudaSuccess: return "no error";
    case cudaErrorInvalidValue: return "invalid argument";
    case cudaErrorMemoryAllocation: return "out of memory";
    case cudaErrorInitializationError: return "initialization error";
    case cudaErrorCudartUnloading: return "driver shutting down";
    case cudaErrorInvalidConfiguration: return "invalid configuration argument";
    case cudaErrorInvalidPitchValue: return "invalid pitch argument";
    case cudaErrorInvalidSymbol: return "invalid device symbol";
    case cudaErrorInvalidMemcpyDirection: return "invalid copy direction for memcpy";
    case cudaErrorMissingConfiguration: return "__global__ function call is not configured";
    case cudaErrorNoDevice: return "no CUDA-capable device is detected";
    case cudaErrorInvalidDevice: return "invalid device ordinal";
    case cudaErrorDeviceNotLicensed: return "device doesn't have valid Grid license";
    case cudaErrorInvalidKernelImage: return "device kernel image is invalid";
    case cudaErrorNoKernelImageForDevice: return "no kernel image is available for execution on the device";
    case cudaErrorInvalidSource: return "device kernel image is invalid";
    case cudaErrorFileNotFound: return "file not found";
    case cudaErrorInvalidResourceHandle: return "invalid resource handle";
    case cudaErrorIllegalState: return "the operation cannot be performed in the present state";
    case cudaErrorSymbolNotFound: return "named symbol not found";
    case cudaErrorNotReady: return "device not ready";
    case cudaErrorIllegalAddress: return "an illegal memory access was encountered";
    case cudaErrorLaunchOutOfResources: return "too many resources requested for launch";
    case cudaErrorLaunchTimeout: return "the launch timed out and was terminated";
    case cudaErrorPeerAccessUnsupported: return "peer access is not supported between these two devices";
    case cudaErrorHostMemoryAlreadyRegistered: return "part or all of the requested memory range is already mapped";
    case cudaErrorHostMemoryNotRegistered: return "pointer does not correspond to a registered memory region";
    case cudaErrorHardwareStackError: return "hardware stack error";
    case cudaErrorIllegalInstruction: return "an illegal instruction was encountered";
    case cudaErrorMisalignedAddress: return "misaligned address";
    case cudaErrorInvalidAddressSpace: return "operation not supported on global/shared address space";
    case cudaErrorInvalidPc: return "invalid program counter";
    case cudaErrorLaunchFailure: return "unspecified launch failure";
    case cudaErrorCooperativeLaunchTooLarge: return "too many blocks in cooperative launch";
    case cudaErrorNotPermitted: return "operation not permitted";
    case cudaErrorNotSupported: return "operation not supported";
    case cudaErrorStreamCaptureUnsupported: return "operation not permitted when stream is capturing";
    case cudaErrorStreamCaptureInvalidated: return "operation failed due to a previous error during capture";
    case cudaErrorStreamCaptureMerge: return "operation would result in a merge of separate capture sequences";
    case cudaErrorStreamCaptureUnmatched: return "capture was not ended in the same stream as it began";
    case cudaErrorStreamCaptureUnjoined: return "capturing stream has unjoined work";
    case cudaErrorStreamCaptureIsolation: return "dependency created on uncaptured work in another stream";
    case cudaErrorStreamCaptureImplicit: return "operation would make the legacy stream depend on a capturing blocking stream";
    case cudaErrorCapturedEvent: return "operation not permitted on an event last recorded in a capturing stream";
    case cudaErrorStreamCaptureWrongThread: return "attempt to terminate a thread-local capture sequence from another thread";
    case cudaErrorTimeout: return "wait operation timed out";
    case cudaErrorGraphExecUpdateFailure: return "the graph update was not performed because it included changes which violated constraints specific to instantiated graph update";
    case cudaErrorDevicesUnavailable: return "CUDA-capable device(s) is/are busy or unavailable";
    case cudaErrorInvalidDeviceFunction: return "invalid device function";
    case cudaErrorProfilerDisabled: return "profiler disabled while using external profiling tool";
    case cudaErrorProfilerNotInitialized: return "profiler not initialized: call cudaProfilerInitialize()";
    case cudaErrorProfilerAlreadyStarted: return "profiler already started";
    case cudaErrorProfilerAlreadyStopped: return "profiler already stopped";
    case cudaErrorInvalidHostPointer: return "invalid host pointer";
    case cudaErrorInvalidDevicePointer: return "invalid device pointer";
    case cudaErrorInvalidTexture: return "invalid texture reference";
    case cudaErrorInvalidTextureBinding: return "texture is not bound to a pointer";
    case cudaErrorInvalidChannelDescriptor: return "invalid channel descriptor";
    case cudaErrorAddressOfConstant: return "invalid address of constant";
    case cudaErrorTextureFetchFailed: return "fetch from texture failed";
    case cudaErrorTextureNotBound: return "cannot fetch from a texture that is not bound";
    case cudaErrorSynchronizationError: return "incorrect use of __syncthreads()";
    case cudaErrorInvalidFilterSetting: return "linear filtering not supported for non-float type";
    case cudaErrorInvalidNormSetting: return "read as normalized float not supported for 32-bit non float type";
    case cudaErrorMixedDeviceExecution: return "device emulation mode and device execution mode cannot be mixed";
    case cudaErrorNotYetImplemented: return "feature not yet implemented";
    case cudaErrorMemoryValueTooLarge: return "memory size or pointer value too large to fit in 32 bit";
    case cudaErrorStubLibrary: return "CUDA driver is a stub library";
    case cudaErrorInsufficientDriver: return "CUDA driver version is insufficient for CUDA runtime version";
    case cudaErrorCallRequiresNewerDriver: return "API call is not supported in the installed CUDA driver";
    case cudaErrorInvalidSurface: return "invalid surface reference";
    case cudaErrorDuplicateVariableName: return "duplicate global variable looked up by string name";
    case cudaErrorDuplicateTextureName: return "duplicate texture looked up by string name";
    case cudaErrorDuplicateSurfaceName: return "duplicate surface looked up by string name";
    case cudaErrorIncompatibleDriverContext: return "incompatible driver context";
    case cudaErrorPriorLaunchFailure: return "unspecified launch failure in prior launch";
    case cudaErrorLaunchMaxDepthExceeded: return "launch would exceed maximum depth of nested launches";
    case cudaErrorLaunchFileScopedTex: return "launch failed because kernel uses unsupported, file-scoped textures (texture objects are supported)";
    case cudaErrorLaunchFileScopedSurf: return "launch failed because kernel uses unsupported, file-scoped surfaces (surface objects are supported)";
    case cudaErrorSyncDepthExceeded: return "cudaDeviceSynchronize failed because caller's grid depth exceeds cudaLimitDevRuntimeSyncDepth";
    case cudaErrorLaunchPendingCountExceeded: return "launch failed because launch would exceed cudaLimitDevRuntimePendingLaunchCount";
    case cudaErrorSoftwareValidityNotEstablished: return "integrity checks failed";
    case cudaErrorStartupFailure: return "startup failure in cuda runtime";
    case cudaErrorDeviceUninitialized: return "invalid device context";
    case cudaErrorMapBufferObjectFailed: return "mapping of buffer object failed";
    case cudaErrorUnmapBufferObjectFailed: return "unmapping of buffer object failed";
    case cudaErrorArrayIsMapped: return "array is mapped";
    case cudaErrorAlreadyMapped: return "resource already mapped";
    case cudaErrorAlreadyAcquired: return "resource already acquired";
    case cudaErrorNotMapped: return "resource not mapped";
    case cudaErrorNotMappedAsArray: return "resource not mapped as array";
    case cudaErrorNotMappedAsPointer: return "resource not mapped as pointer";
    case cudaErrorECCUncorrectable: return "uncorrectable ECC error encountered";
    case cudaErrorUnsupportedLimit: return "limit is not supported on this architecture";
    case cudaErrorDeviceAlreadyInUse: return "exclusive-thread device already in use by a different thread";
    case cudaErrorInvalidPtx: return "a PTX JIT compilation failed";
    case cudaErrorInvalidGraphicsContext: return "invalid OpenGL or DirectX context";
    case cudaErrorNvlinkUncorrectable: return "uncorrectable NVLink error detected during the execution";
    case cudaErrorJitCompilerNotFound: return "PTX JIT compiler library not found";
    case cudaErrorUnsupportedPtxVersion: return "the provided PTX was compiled with an unsupported toolchain.";
    case cudaErrorJitCompilationDisabled: return "PTX JIT compilation was disabled";
    case cudaErrorUnsupportedExecAffinity: return "the provided execution affinity is not supported by the device";
    case cudaErrorUnsupportedDevSideSync: return "the PTX contains an unsupported call to cudaDeviceSynchronize";
    case cudaErrorContained: return "an exception occurred on the device that is now contained by the GPU's error containment capability";
    case cudaErrorSharedObjectSymbolNotFound: return "shared object symbol not found";
    case cudaErrorSharedObjectInitFailed: return "shared object initialization failed";
    case cudaErrorOperatingSystem: return "OS call failed or operation not supported on this OS";
    case cudaErrorLossyQuery: return "the query would discard semantically important information";
    case cudaErrorLaunchIncompatibleTexturing: return "launch uses incompatible texturing mode";
    case cudaErrorPeerAccessAlreadyEnabled: return "peer access is already enabled";
    case cudaErrorPeerAccessNotEnabled: return "peer access has not been enabled";
    case cudaErrorSetOnActiveProcess: return "cannot set while device is active in this process";
    case cudaErrorContextIsDestroyed: return "context is destroyed";
    case cudaErrorAssert: return "device-side assert triggered";
    case cudaErrorTooManyPeers: return "peer mapping resources exhausted";
    case cudaErrorTensorMemoryLeak: return "tensor memory was not completely deallocated when a kernel exited";
    case cudaErrorSystemNotReady: return "system not yet initialized";
    case cudaErrorSystemDriverMismatch: return "system has unsupported display driver / cuda driver combination";
    case cudaErrorCompatNotSupportedOnDevice: return "forward compatibility was attempted on non supported HW";
    case cudaErrorMpsConnectionFailed: return "MPS client failed to connect to the MPS control daemon or the MPS server";
    case cudaErrorMpsRpcFailure: return "the remote procedural call between the MPS server and the MPS client failed";
    case cudaErrorMpsServerNotReady: return "MPS server is not ready to accept new MPS client requests";
    case cudaErrorMpsMaxClientsReached: return "the hardware resources required to create MPS client have been exhausted";
    case cudaErrorMpsMaxConnectionsReached: return "the hardware resources required to support device connections have been exhausted";
    case cudaErrorMpsClientTerminated: return "the MPS client has been terminated by the server";
    case cudaErrorCdpNotSupported: return "the module is using CUDA Dynamic Parallelism, but the current configuration, like MPS, does not support it";
    case cudaErrorCdpVersionMismatch: return "the module uses an unsupported interaction between different versions of CUDA Dynamic Parallelism";
    case cudaErrorExternalDevice: return "an async error has occurred in a device outside of CUDA";
    case cudaErrorInvalidClusterSize: return "invalid cluster size";
    case cudaErrorFunctionNotLoaded: return "function not loaded";
    case cudaErrorInvalidResourceType: return "invalid resource type";
    case cudaErrorInvalidResourceConfiguration: return "invalid resource configuration";
    case cudaErrorApiFailureBase: return "unhandled CUDA driver error";
    case cudaErrorUnknown: return "unknown error";
    default: return "unrecognized error code";
  }
}
const char *cudaGetErrorName(cudaError_t e) {
  switch (e) {
    case cudaSuccess: return "cudaSuccess";
    case cudaErrorInvalidValue: return "cudaErrorInvalidValue";
    case cudaErrorMemoryAllocation: return "cudaErrorMemoryAllocation";
    case cudaErrorInitializationError: return "cudaErrorInitializationError";
    case cudaErrorCudartUnloading: return "cudaErrorCudartUnloading";
    case cudaErrorProfilerDisabled: return "cudaErrorProfilerDisabled";
    case cudaErrorProfilerNotInitialized: return "cudaErrorProfilerNotInitialized";
    case cudaErrorProfilerAlreadyStarted: return "cudaErrorProfilerAlreadyStarted";
    case cudaErrorProfilerAlreadyStopped: return "cudaErrorProfilerAlreadyStopped";
    case cudaErrorInvalidConfiguration: return "cudaErrorInvalidConfiguration";
    case cudaErrorInvalidPitchValue: return "cudaErrorInvalidPitchValue";
    case cudaErrorInvalidSymbol: return "cudaErrorInvalidSymbol";
    case cudaErrorInvalidHostPointer: return "cudaErrorInvalidHostPointer";
    case cudaErrorInvalidDevicePointer: return "cudaErrorInvalidDevicePointer";
    case cudaErrorInvalidTexture: return "cudaErrorInvalidTexture";
    case cudaErrorInvalidTextureBinding: return "cudaErrorInvalidTextureBinding";
    case cudaErrorInvalidChannelDescriptor: return "cudaErrorInvalidChannelDescriptor";
    case cudaErrorInvalidMemcpyDirection: return "cudaErrorInvalidMemcpyDirection";
    case cudaErrorAddressOfConstant: return "cudaErrorAddressOfConstant";
    case cudaErrorTextureFetchFailed: return "cudaErrorTextureFetchFailed";
    case cudaErrorTextureNotBound: return "cudaErrorTextureNotBound";
    case cudaErrorSynchronizationError: return "cudaErrorSynchronizationError";
    case cudaErrorInvalidFilterSetting: return "cudaErrorInvalidFilterSetting";
    case cudaErrorInvalidNormSetting: return "cudaErrorInvalidNormSetting";
    case cudaErrorMixedDeviceExecution: return "cudaErrorMixedDeviceExecution";
    case cudaErrorNotYetImplemented: return "cudaErrorNotYetImplemented";
    case cudaErrorMemoryValueTooLarge: return "cudaErrorMemoryValueTooLarge";
    case cudaErrorStubLibrary: return "cudaErrorStubLibrary";
    case cudaErrorInsufficientDriver: return "cudaErrorInsufficientDriver";
    case cudaErrorCallRequiresNewerDriver: return "cudaErrorCallRequiresNewerDriver";
    case cudaErrorInvalidSurface: return "cudaErrorInvalidSurface";
    case cudaErrorDuplicateVariableName: return "cudaErrorDuplicateVariableName";
    case cudaErrorDuplicateTextureName: return "cudaErrorDuplicateTextureName";
    case cudaErrorDuplicateSurfaceName: return "cudaErrorDuplicateSurfaceName";
    case cudaErrorDevicesUnavailable: return "cudaErrorDevicesUnavailable";
    case cudaErrorIncompatibleDriverContext: return "cudaErrorIncompatibleDriverContext";
    case cudaErrorMissingConfiguration: return "cudaErrorMissingConfiguration";
    case cudaErrorPriorLaunchFailure: return "cudaErrorPriorLaunchFailure";
    case cudaErrorLaunchMaxDepthExceeded: return "cudaErrorLaunchMaxDepthExceeded";
    case cudaErrorLaunchFileScopedTex: return "cudaErrorLaunchFileScopedTex";
    case cudaErrorLaunchFileScopedSurf: return "cudaErrorLaunchFileScopedSurf";
    case cudaErrorSyncDepthExceeded: return "cudaErrorSyncDepthExceeded";
    case cudaErrorLaunchPendingCountExceeded: return "cudaErrorLaunchPendingCountExceeded";
    case cudaErrorInvalidDeviceFunction: return "cudaErrorInvalidDeviceFunction";
    case cudaErrorNoDevice: return "cudaErrorNoDevice";
    case cudaErrorInvalidDevice: return "cudaErrorInvalidDevice";
    case cudaErrorDeviceNotLicensed: return "cudaErrorDeviceNotLicensed";
    case cudaErrorSoftwareValidityNotEstablished: return "cudaErrorSoftwareValidityNotEstablished";
    case cudaErrorStartupFailure: return "cudaErrorStartupFailure";
    case cudaErrorInvalidKernelImage: return "cudaErrorInvalidKernelImage";
    case cudaErrorDeviceUninitialized: return "cudaErrorDeviceUninitialized";
    case cudaErrorMapBufferObjectFailed: return "cudaErrorMapBufferObjectFailed";
    case cudaErrorUnmapBufferObjectFailed: return "cudaErrorUnmapBufferObjectFailed";
    case cudaErrorArrayIsMapped: return "cudaErrorArrayIsMapped";
    case cudaErrorAlreadyMapped: return "cudaErrorAlreadyMapped";
    case cudaErrorNoKernelImageForDevice: return "cudaErrorNoKernelImageForDevice";
    case cudaErrorAlreadyAcquired: return "cudaErrorAlreadyAcquired";
    case cudaErrorNotMapped: return "cudaErrorNotMapped";
    case cudaErrorNotMappedAsArray: return "cudaErrorNotMappedAsArray";
    case cudaErrorNotMappedAsPointer: return "cudaErrorNotMappedAsPointer";
    case cudaErrorECCUncorrectable: return "cudaErrorECCUncorrectable";
    case cudaErrorUnsupportedLimit: return "cudaErrorUnsupportedLimit";
    case cudaErrorDeviceAlreadyInUse: return "cudaErrorDeviceAlreadyInUse";
    case cudaErrorPeerAccessUnsupported: return "cudaErrorPeerAccessUnsupported";
    case cudaErrorInvalidPtx: return "cudaErrorInvalidPtx";
    case cudaErrorInvalidGraphicsContext: return "cudaErrorInvalidGraphicsContext";
    case cudaErrorNvlinkUncorrectable: return "cudaErrorNvlinkUncorrectable";
    case cudaErrorJitCompilerNotFound: return "cudaErrorJitCompilerNotFound";
    case cudaErrorUnsupportedPtxVersion: return "cudaErrorUnsupportedPtxVersion";
    case cudaErrorJitCompilationDisabled: return "cudaErrorJitCompilationDisabled";
    case cudaErrorUnsupportedExecAffinity: return "cudaErrorUnsupportedExecAffinity";
    case cudaErrorUnsupportedDevSideSync: return "cudaErrorUnsupportedDevSideSync";
    case cudaErrorContained: return "cudaErrorContained";
    case cudaErrorInvalidSource: return "cudaErrorInvalidSource";
    case cudaErrorFileNotFound: return "cudaErrorFileNotFound";
    case cudaErrorSharedObjectSymbolNotFound: return "cudaErrorSharedObjectSymbolNotFound";
    case cudaErrorSharedObjectInitFailed: return "cudaErrorSharedObjectInitFailed";
    case cudaErrorOperatingSystem: return "cudaErrorOperatingSystem";
    case cudaErrorInvalidResourceHandle: return "cudaErrorInvalidResourceHandle";
    case cudaErrorIllegalState: return "cudaErrorIllegalState";
    case cudaErrorLossyQuery: return "cudaErrorLossyQuery";
    case cudaErrorSymbolNotFound: return "cudaErrorSymbolNotFound";
    case cudaErrorNotReady: return "cudaErrorNotReady";
    case cudaErrorIllegalAddress: return "cudaErrorIllegalAddress";
    case cudaErrorLaunchOutOfResources: return "cudaErrorLaunchOutOfResources";
    case cudaErrorLaunchTimeout: return "cudaErrorLaunchTimeout";
    case cudaErrorLaunchIncompatibleTexturing: return "cudaErrorLaunchIncompatibleTexturing";
    case cudaErrorPeerAccessAlreadyEnabled: return "cudaErrorPeerAccessAlreadyEnabled";
    case cudaErrorPeerAccessNotEnabled: return "cudaErrorPeerAccessNotEnabled";
    case cudaErrorSetOnActiveProcess: return "cudaErrorSetOnActiveProcess";
    case cudaErrorContextIsDestroyed: return "cudaErrorContextIsDestroyed";
    case cudaErrorAssert: return "cudaErrorAssert";
    case cudaErrorTooManyPeers: return "cudaErrorTooManyPeers";
    case cudaErrorHostMemoryAlreadyRegistered: return "cudaErrorHostMemoryAlreadyRegistered";
    case cudaErrorHostMemoryNotRegistered: return "cudaErrorHostMemoryNotRegistered";
    case cudaErrorHardwareStackError: return "cudaErrorHardwareStackError";
    case cudaErrorIllegalInstruction: return "cudaErrorIllegalInstruction";
    case cudaErrorMisalignedAddress: return "cudaErrorMisalignedAddress";
    case cudaErrorInvalidAddressSpace: return "cudaErrorInvalidAddressSpace";
    case cudaErrorInvalidPc: return "cudaErrorInvalidPc";
    case cudaErrorLaunchFailure: return "cudaErrorLaunchFailure";
    case cudaErrorCooperativeLaunchTooLarge: return "cudaErrorCooperativeLaunchTooLarge";
    case cudaErrorTensorMemoryLeak: return "cudaErrorTensorMemoryLeak";
    case cudaErrorNotPermitted: return "cudaErrorNotPermitted";
    case cudaErrorNotSupported: return "cudaErrorNotSupported";
    case cudaErrorSystemNotReady: return "cudaErrorSystemNotReady";
    case cudaErrorSystemDriverMismatch: return "cudaErrorSystemDriverMismatch";
    case cudaErrorCompatNotSupportedOnDevice: return "cudaErrorCompatNotSupportedOnDevice";
    case cudaErrorMpsConnectionFailed: return "cudaErrorMpsConnectionFailed";
    case cudaErrorMpsRpcFailure: return "cudaErrorMpsRpcFailure";
    case cudaErrorMpsServerNotReady: return "cudaErrorMpsServerNotReady";
    case cudaErrorMpsMaxClientsReached: return "cudaErrorMpsMaxClientsReached";
    case cudaErrorMpsMaxConnectionsReached: return "cudaErrorMpsMaxConnectionsReached";
    case cudaErrorMpsClientTerminated: return "cudaErrorMpsClientTerminated";
    case cudaErrorCdpNotSupported: return "cudaErrorCdpNotSupported";
    case cudaErrorCdpVersionMismatch: return "cudaErrorCdpVersionMismatch";
    case cudaErrorStreamCaptureUnsupported: return "cudaErrorStreamCaptureUnsupported";
    case cudaErrorStreamCaptureInvalidated: return "cudaErrorStreamCaptureInvalidated";
    case cudaErrorStreamCaptureMerge: return "cudaErrorStreamCaptureMerge";
    case cudaErrorStreamCaptureUnmatched: return "cudaErrorStreamCaptureUnmatched";
    case cudaErrorStreamCaptureUnjoined: return "cudaErrorStreamCaptureUnjoined";
    case cudaErrorStreamCaptureIsolation: return "cudaErrorStreamCaptureIsolation";
    case cudaErrorStreamCaptureImplicit: return "cudaErrorStreamCaptureImplicit";
    case cudaErrorCapturedEvent: return "cudaErrorCapturedEvent";
    case cudaErrorStreamCaptureWrongThread: return "cudaErrorStreamCaptureWrongThread";
    case cudaErrorTimeout: return "cudaErrorTimeout";
    case cudaErrorGraphExecUpdateFailure: return "cudaErrorGraphExecUpdateFailure";
    case cudaErrorExternalDevice: return "cudaErrorExternalDevice";
    case cudaErrorInvalidClusterSize: return "cudaErrorInvalidClusterSize";
    case cudaErrorFunctionNotLoaded: return "cudaErrorFunctionNotLoaded";
    case cudaErrorInvalidResourceType: return "cudaErrorInvalidResourceType";
    case cudaErrorInvalidResourceConfiguration: return "cudaErrorInvalidResourceConfiguration";
    case cudaErrorUnknown: return "cudaErrorUnknown";
    case cudaErrorApiFailureBase: return "cudaErrorApiFailureBase";
  }
  return "unrecognized error code";
}
