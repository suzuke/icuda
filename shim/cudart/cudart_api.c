// shim/cudart/cudart_api.c - the runtime entry points ggml-cuda links against beyond the classic launch ABI: streams,
// events, copies and fills, device queries, per-kernel attributes and explicit launches. Compiled against the real
// cuda_runtime_api.h, so every signature and struct layout is the compiler's, not a transcription.
// Origin: macuda cuda-shim/libtinycudart/cudart_api.c @ 4dfe821. Audit E/F row "libtinycudart/cudart_api.c": fix
// (H3, M4, M12, L1-L7, with M3, M9, M10, L10, L11).
// Port:
//   H3   one copy implementation (icudart_memcpy) behind cudaMemcpy, cudaMemcpyAsync, cudaMemcpyPeerAsync, graph replay
//        and cuBLAS. A pointer is device memory only when it lies inside an allocation this library made; anything
//        else is host memory and never reaches the GPU as an address. cudaMemcpyDefault is resolved by that
//        ownership; an explicit kind that contradicts it, an unknown kind, or a range that runs off an allocation is
//        refused. Device-to-device copies and fills require device memory on both ends.
//   H2   (cudart side) stream handles are this library's own objects: 0 and cudaStreamLegacy are the legacy stream,
//        cudaStreamPerThread is the calling thread's own stream, and an unknown handle is refused, never dereferenced.
//   M4   launch attributes are honoured or refused: scheduling hints (programmatic serialisation, priority, ...) are
//        satisfied by this driver's in-order queue; a cluster bigger than one block, a cooperative launch, and the
//        rest are cudaErrorNotSupported. Dynamic shared memory above what the kernel opted in to is refused.
//   M9   NULL out-parameters and NULL launch configs are cudaErrorInvalidValue.
//   M10  the lazily loaded copy2d kernel and the attribute table are once-initialised or locked.
//   M12  one attribute table answers both cudaDeviceGetAttribute and cudaGetDeviceProperties, and it reports 0 for
//        every capability this library does not provide (unified addressing, mapped and registered host memory,
//        concurrent kernels, copy/compute overlap, stream priorities).
//   L1   the limits come from the card's compute capability; the remaining per-SKU numbers (L2, bus, clocks) are
//        nominal per architecture and say so. A driver error while describing the device is returned, not hidden.
//   L3   cudaEventDestroy destroys.  L4 stream and event flags are validated.  L6 occupancy validates the block size
//        and uses the architecture's threads per SM.  L7 cudaDeviceGetPCIBusId refuses len <= 0.  L11 2-D copies check
//        their extents with overflow-safe arithmetic.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "icudart.h"

// ---------------------------------------------------------------------------------------------------------------------
// streams

static pthread_mutex_t g_slock = PTHREAD_MUTEX_INITIALIZER;
static icudart_stream_t **g_streams; static size_t g_nstreams, g_scap;

static int stream_add(icudart_stream_t *s) {
  pthread_mutex_lock(&g_slock);
  if (g_nstreams == g_scap) {
    size_t c = g_scap ? g_scap * 2 : 16;
    icudart_stream_t **a = realloc(g_streams, c * sizeof(*a));
    if (!a) { pthread_mutex_unlock(&g_slock); return -1; }
    g_streams = a; g_scap = c;
  }
  g_streams[g_nstreams++] = s;
  pthread_mutex_unlock(&g_slock);
  return 0;
}
// removes s; 0 when it was there
static int stream_remove(icudart_stream_t *s) {
  int rc = -1;
  pthread_mutex_lock(&g_slock);
  for (size_t i = 0; i < g_nstreams; i++) if (g_streams[i] == s) { g_streams[i] = g_streams[--g_nstreams]; rc = 0; break; }
  pthread_mutex_unlock(&g_slock);
  return rc;
}
static int stream_known(const void *p) {
  int ok = 0;
  pthread_mutex_lock(&g_slock);
  for (size_t i = 0; i < g_nstreams && !ok; i++) ok = (const void *)g_streams[i] == p && !g_streams[i]->per_thread;
  pthread_mutex_unlock(&g_slock);
  return ok;
}

// cudaStreamPerThread: one stream per host thread, made on first use and destroyed when the thread exits
static _Thread_local icudart_stream_t *t_pts;
static pthread_once_t g_pts_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_pts_key;
static void pts_free(void *p) {
  icudart_stream_t *s = p;
  stream_remove(s);
  tinynv_stream_sync(s->nv);
  tinynv_stream_destroy(s->nv);
  free(s);
}
static void pts_key(void) { pthread_key_create(&g_pts_key, pts_free); }
static cudaError_t per_thread_stream(icudart_stream_t **out) {
  if (!t_pts) {
    pthread_once(&g_pts_once, pts_key);
    icudart_stream_t *s = calloc(1, sizeof(*s));
    if (!s) { (void)icudart_err(cudaErrorMemoryAllocation); return cudaErrorMemoryAllocation; }
    *s = (icudart_stream_t){ ICUDART_STREAM_MAGIC, NULL, cudaStreamDefault, 0, 1, NULL };
    tinynv_status_t st = tinynv_stream_create(icudart_dev(), &s->nv);
    if (st != TINYNV_OK) { free(s); cudaError_t e = icudart_status(st, 0, "cudaStreamPerThread"); return e ? e : cudaErrorUnknown; }
    if (stream_add(s)) { tinynv_stream_destroy(s->nv); free(s); (void)icudart_err(cudaErrorMemoryAllocation); return cudaErrorMemoryAllocation; }
    pthread_setspecific(g_pts_key, s);
    t_pts = s;
  }
  *out = t_pts;
  return cudaSuccess;
}
cudaError_t icudart_stream(cudaStream_t h, icudart_stream_t **out) {
  if (h == NULL || h == cudaStreamLegacy) { *out = icudart_legacy_stream(); return cudaSuccess; }
  if (h == cudaStreamPerThread) return per_thread_stream(out);
  if (!stream_known(h)) {
    icudart_log("stream handle %p was not made by cudaStreamCreate* (or was destroyed)", (void *)h);
    (void)icudart_err(cudaErrorInvalidResourceHandle);
    return cudaErrorInvalidResourceHandle;   // spelled out: every caller reads *out only on success
  }
  *out = (icudart_stream_t *)h;
  return cudaSuccess;
}
static cudaError_t sync_one(icudart_stream_t *s) {
  tinynv_status_t st = tinynv_stream_needs_wait(s->nv) ? tinynv_stream_sync(s->nv) : tinynv_stream_flush(s->nv);
  return icudart_status(st, 1, "stream synchronise");
}
// s NULL: every stream (cudaDeviceSynchronize)
cudaError_t icudart_sync(icudart_stream_t *s) {
  if (s) return sync_one(s);
  cudaError_t e = sync_one(icudart_legacy_stream());
  pthread_mutex_lock(&g_slock);
  for (size_t i = 0; i < g_nstreams && !e; i++) {
    tinynv_status_t st = tinynv_stream_sync(g_streams[i]->nv);
    if (st != TINYNV_OK) { pthread_mutex_unlock(&g_slock); return icudart_status(st, 1, "device synchronise"); }
  }
  pthread_mutex_unlock(&g_slock);
  return e;
}

cudaError_t cudaStreamCreateWithFlags(cudaStream_t *out, unsigned flags) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!out || (flags & ~(unsigned)cudaStreamNonBlocking)) return icudart_err(cudaErrorInvalidValue);
  icudart_stream_t *s = calloc(1, sizeof(*s));
  if (!s) return icudart_err(cudaErrorMemoryAllocation);
  *s = (icudart_stream_t){ ICUDART_STREAM_MAGIC, NULL, flags, 0, 0, NULL };
  tinynv_status_t st = tinynv_stream_create(icudart_dev(), &s->nv);
  if (st != TINYNV_OK) { free(s); return icudart_status(st, 0, "cudaStreamCreateWithFlags"); }
  if (stream_add(s)) { tinynv_stream_destroy(s->nv); free(s); return icudart_err(cudaErrorMemoryAllocation); }
  *out = (cudaStream_t)s;
  return cudaSuccess;
}
cudaError_t cudaStreamDestroy(cudaStream_t h) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (h == NULL || h == cudaStreamLegacy || h == cudaStreamPerThread) return icudart_err(cudaErrorInvalidResourceHandle);
  icudart_stream_t *s;
  if ((e = icudart_stream(h, &s))) return e;
  if (icudart_capturing(s)) return icudart_err(cudaErrorStreamCaptureUnsupported);
  stream_remove(s);
  s->magic = 0;
  tinynv_status_t st = tinynv_stream_destroy(s->nv);
  free(s);
  return icudart_status(st, 0, "cudaStreamDestroy");
}
cudaError_t cudaStreamSynchronize(cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if ((e = icudart_capture_sync(s, 0))) return e;
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  ICUDART_TRACE("streamSynchronize %p", (void *)h);
  icudart_count_sync();
  return icudart_sync(s);
}

// ---------------------------------------------------------------------------------------------------------------------
// events

#define ICUDART_EVENT_MAGIC 0x69436576u
typedef struct { uint32_t magic; tinynv_event_t nv; unsigned flags; unsigned long cap; } event_t;
static pthread_mutex_t g_elock = PTHREAD_MUTEX_INITIALIZER;
static event_t **g_events; static size_t g_nevents, g_ecap;
static event_t *event_get(cudaEvent_t h) {
  event_t *ev = NULL;
  pthread_mutex_lock(&g_elock);
  for (size_t i = 0; i < g_nevents; i++) if ((void *)g_events[i] == (void *)h) { ev = g_events[i]; break; }
  pthread_mutex_unlock(&g_elock);
  if (!ev) icudart_log("event handle %p was not made by cudaEventCreate* (or was destroyed)", (void *)h);
  return ev;
}

cudaError_t cudaEventCreateWithFlags(cudaEvent_t *out, unsigned flags) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!out || (flags & ~(unsigned)(cudaEventBlockingSync | cudaEventDisableTiming | cudaEventInterprocess))) return icudart_err(cudaErrorInvalidValue);
  if (flags & cudaEventInterprocess) return icudart_unsupported("cudaEventCreateWithFlags(cudaEventInterprocess)", "no interprocess events");
  // BlockingSync is a hint about how the host waits; DisableTiming only forgoes cudaEventElapsedTime, which is not provided
  event_t *ev = calloc(1, sizeof(*ev));
  if (!ev) return icudart_err(cudaErrorMemoryAllocation);
  ev->magic = ICUDART_EVENT_MAGIC; ev->flags = flags;
  tinynv_status_t st = tinynv_event_create(icudart_dev(), &ev->nv);
  if (st != TINYNV_OK) { free(ev); return icudart_status(st, 0, "cudaEventCreateWithFlags"); }
  pthread_mutex_lock(&g_elock);
  if (g_nevents == g_ecap) {
    size_t c = g_ecap ? g_ecap * 2 : 16;
    event_t **a = realloc(g_events, c * sizeof(*a));
    if (!a) { pthread_mutex_unlock(&g_elock); tinynv_event_destroy(ev->nv); free(ev); return icudart_err(cudaErrorMemoryAllocation); }
    g_events = a; g_ecap = c;
  }
  g_events[g_nevents++] = ev;
  pthread_mutex_unlock(&g_elock);
  *out = (cudaEvent_t)ev;
  return cudaSuccess;
}
cudaError_t cudaEventDestroy(cudaEvent_t h) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  event_t *ev = NULL;
  pthread_mutex_lock(&g_elock);
  for (size_t i = 0; i < g_nevents; i++) if ((void *)g_events[i] == (void *)h) { ev = g_events[i]; g_events[i] = g_events[--g_nevents]; break; }
  pthread_mutex_unlock(&g_elock);
  if (!ev) return icudart_err(cudaErrorInvalidResourceHandle);
  tinynv_status_t st = tinynv_event_destroy(ev->nv);
  ev->magic = 0;
  free(ev);
  return icudart_status(st, 0, "cudaEventDestroy");
}
cudaError_t cudaEventRecord(cudaEvent_t h, cudaStream_t sh) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(sh, &s))) return e;
  event_t *ev = event_get(h);
  if (!ev) return icudart_err(cudaErrorInvalidResourceHandle);
  if (icudart_capturing(s)) { ev->cap = icudart_capture_id(s); return cudaSuccess; }   // an ordering mark inside the capture
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  ev->cap = 0;
  return icudart_status(tinynv_event_record(ev->nv, s->nv), 1, "cudaEventRecord");
}
cudaError_t cudaStreamWaitEvent(cudaStream_t sh, cudaEvent_t h, unsigned flags) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(sh, &s))) return e;
  event_t *ev = event_get(h);
  if (!ev) return icudart_err(cudaErrorInvalidResourceHandle);
  if (flags) return icudart_unsupported("cudaStreamWaitEvent(cudaEventWaitExternal)", "graph-only flag");
  if (icudart_capturing(s) || icudart_capture_active(ev->cap)) return icudart_capture_wait(s, ev->cap);
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  return icudart_status(tinynv_stream_wait_event(s->nv, ev->nv), 1, "cudaStreamWaitEvent");
}
cudaError_t cudaEventSynchronize(cudaEvent_t h) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  event_t *ev = event_get(h);
  if (!ev) return icudart_err(cudaErrorInvalidResourceHandle);
  if (icudart_capture_active(ev->cap)) return icudart_err(cudaErrorCapturedEvent);   // recorded inside a running capture
  icudart_count_sync();
  ICUDART_TRACE("eventSynchronize %p", (void *)h);
  return icudart_status(tinynv_event_sync(ev->nv), 1, "cudaEventSynchronize");
}

// ---------------------------------------------------------------------------------------------------------------------
// copies and fills (H3)

extern unsigned char icudart_cubin_copy2d[];   // xxd -i output (shim/shim.mk)
extern unsigned int icudart_cubin_copy2d_len;
static pthread_once_t g_copy2d_once = PTHREAD_ONCE_INIT;
static tinynv_kernel_t g_copy2d;
static int g_d2d_kernel;
// DEVICE-TO-DEVICE COPIES AS A KERNEL on a card, by default (macuda B, 2026-10-15: each copy-engine copy cuts the
// launch chain; as a kernel it is ~1 us). TINYCUDART_D2D_KERNEL=0 keeps them on the copy engine. The null device runs
// no kernels, so it keeps the driver's copy.
static void copy2d_load(void) {
  const char *env = getenv("TINYCUDART_D2D_KERNEL");
  g_d2d_kernel = !(env && env[0] == '0');
  const void *c; size_t n; tinynv_module_t mod;
  if (icudart_is_null_device() || !icudart_card_cc()) return;
  if (icudart_internal_cubin("copy2d", icudart_cubin_copy2d, icudart_cubin_copy2d_len, &c, &n) ||
      tinynv_module_load(icudart_dev(), c, n, &mod) != TINYNV_OK || tinynv_get_kernel(mod, "tinycudart_copy2d", &g_copy2d) != TINYNV_OK) {
    g_copy2d = NULL;
    icudart_log("strided copies go row by row: the copy2d kernel is not available on this device (%s)", tinynv_last_error());
  }
}
// One kernel launch for `height` rows of `width` bytes (shim/kernels/copy2d.cu). -1: no kernel here, use the driver.
static int copy2d_kernel(icudart_stream_t *s, void *dst, size_t dpitch, const void *src, size_t spitch, size_t width,
                         size_t height, cudaError_t *err) {
  pthread_once(&g_copy2d_once, copy2d_load);
  if (!g_copy2d || dpitch > INT64_MAX || spitch > INT64_MAX || width > INT64_MAX) return -1;
  unsigned long long a = (unsigned long long)(uintptr_t)dst | (unsigned long long)(uintptr_t)src | dpitch | spitch | width;
  int vec = !(a & 15) ? 16 : !(a & 7) ? 8 : !(a & 3) ? 4 : 1;
  struct __attribute__((packed)) { unsigned long long src, dst; long long spitch, dpitch, width, height; int vec; } prm;
  unsigned long long units = width / (unsigned)vec;
  unsigned gx = (unsigned)((units + 255) / 256);
  if (gx > 4096) gx = 4096;
  if (!gx) gx = 1;
  for (size_t r0 = 0; r0 < height; r0 += 65535) {
    size_t rows = height - r0 < 65535 ? height - r0 : 65535;
    prm.src = (unsigned long long)(uintptr_t)src + (unsigned long long)r0 * spitch;
    prm.dst = (unsigned long long)(uintptr_t)dst + (unsigned long long)r0 * dpitch;
    prm.spitch = (long long)spitch; prm.dpitch = (long long)dpitch; prm.width = (long long)width; prm.height = (long long)rows; prm.vec = vec;
    if ((*err = icudart_launch_now(s, g_copy2d, "tinycudart_copy2d", (icudart_dim3){ gx, (unsigned)rows, 1 }, (icudart_dim3){ 256, 1, 1 }, 0, &prm, sizeof prm)))
      return 0;
  }
  *err = cudaSuccess;
  return 0;
}
static const char *kind_name(int k) {
  static const char *n[] = { "host-to-host", "host-to-device", "device-to-host", "device-to-device", "default" };
  return k >= 0 && k <= 4 ? n[k] : "invalid";
}
// The kind a copy really is, from who owns each end. Refuses an unknown kind (cudaErrorInvalidMemcpyDirection), a range
// that runs off an allocation, and an explicit kind the pointers contradict (cudaErrorInvalidValue).
static cudaError_t resolve_kind(void *dst, size_t dn, const void *src, size_t sn, int kind, int *out) {
  if (kind < cudaMemcpyHostToHost || kind > cudaMemcpyDefault) {
    icudart_log("memcpy: kind %d is not a cudaMemcpyKind", kind);
    (void)icudart_err(cudaErrorInvalidMemcpyDirection);
    return cudaErrorInvalidMemcpyDirection;   // spelled out: callers read *out only on success
  }
  int dk = icudart_ptr_kind(dst, dn), sk = icudart_ptr_kind(src, sn);
  if (dk == ICUDART_PTR_BAD || sk == ICUDART_PTR_BAD) {
    icudart_log("memcpy: the %s range runs past the end of a device allocation", dk == ICUDART_PTR_BAD ? "destination" : "source");
    (void)icudart_err(cudaErrorInvalidValue);
    return cudaErrorInvalidValue;
  }
  int real = (dk == ICUDART_PTR_DEVICE ? 1 : 0) | (sk == ICUDART_PTR_DEVICE ? 2 : 0);
  static const int of[4] = { cudaMemcpyHostToHost, cudaMemcpyHostToDevice, cudaMemcpyDeviceToHost, cudaMemcpyDeviceToDevice };
  if (kind != cudaMemcpyDefault && kind != of[real]) {
    icudart_log("memcpy: kind %s, but the destination is %s memory and the source %s memory; refused", kind_name(kind),
                dk == ICUDART_PTR_DEVICE ? "device" : "host", sk == ICUDART_PTR_DEVICE ? "device" : "host");
    (void)icudart_err(cudaErrorInvalidValue);
    return cudaErrorInvalidValue;
  }
  *out = of[real];
  return cudaSuccess;
}
// Queue one contiguous copy whose kind is resolved.
static cudaError_t dispatch(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind) {
  tinynv_status_t st;
  switch (kind) {
    case cudaMemcpyHostToDevice: st = tinynv_memcpy_htod(s->nv, (tinynv_devptr_t)(uintptr_t)dst, src, n); break;
    case cudaMemcpyDeviceToHost: st = tinynv_memcpy_dtoh(s->nv, dst, (tinynv_devptr_t)(uintptr_t)src, n); break;
    case cudaMemcpyDeviceToDevice: {
      pthread_once(&g_copy2d_once, copy2d_load);
      uintptr_t d = (uintptr_t)dst, sp = (uintptr_t)src;
      int overlap = d != sp && d < sp + n && sp < d + n;   // overlapping ranges keep the copy engine's refusal
      cudaError_t e;
      if (g_d2d_kernel && !overlap && copy2d_kernel(s, dst, n, src, n, n, 1, &e) == 0) return e;
      st = tinynv_memcpy_dtod(s->nv, (tinynv_devptr_t)d, (tinynv_devptr_t)sp, n);
      break;
    }
    default:   // host to host, in stream order: the work before it may write the source
      st = tinynv_stream_sync(s->nv);
      if (st == TINYNV_OK) memmove(dst, src, n);
      break;
  }
  return icudart_status(st, 1, "memcpy");
}
cudaError_t icudart_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind, int sync) {
  int real;
  cudaError_t e;
  if (!n) return kind >= 0 && kind <= cudaMemcpyDefault ? cudaSuccess : icudart_err(cudaErrorInvalidMemcpyDirection);
  if (!dst || !src) return icudart_err(cudaErrorInvalidValue);
  if ((e = resolve_kind(dst, n, src, n, kind, &real))) return e;
  if (icudart_capturing(s)) return icudart_capture_memcpy(s, dst, src, n, real);
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  ICUDART_TRACE("memcpy%s %s %zu bytes stream=%p", sync ? "" : "Async", kind_name(real), n, (void *)s);
  icudart_count_copy(real, n);
  if ((e = dispatch(s, dst, src, n, real))) return e;
  return sync ? icudart_sync(s) : cudaSuccess;
}
cudaError_t icudart_memset(icudart_stream_t *s, void *p, int v, size_t n, int sync) {
  cudaError_t e;
  if (!n) return cudaSuccess;
  if (icudart_ptr_kind(p, n) != ICUDART_PTR_DEVICE) {
    icudart_log("memset of %zu bytes at %p: not inside a device allocation; refused", n, p);
    return icudart_err(cudaErrorInvalidValue);
  }
  if (icudart_capturing(s)) return icudart_capture_memset(s, p, v, n);
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  ICUDART_TRACE("memset%s %zu bytes = %d", sync ? "" : "Async", n, v);
  icudart_count_copy(0, n);
  if ((e = icudart_status(tinynv_memset(s->nv, (tinynv_devptr_t)(uintptr_t)p, v, n), 1, "memset"))) return e;
  return sync ? icudart_sync(s) : cudaSuccess;
}
// extent of `height` rows `pitch` apart, each `width` wide; 0 on overflow
static size_t extent2d(size_t pitch, size_t width, size_t height) {
  size_t a, b;
  if (__builtin_mul_overflow(pitch, height - 1, &a) || __builtin_add_overflow(a, width, &b)) return 0;
  return b;
}
cudaError_t icudart_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src, size_t spitch, size_t width,
                             size_t height, int kind) {
  cudaError_t e;
  int real;
  if (kind < cudaMemcpyHostToHost || kind > cudaMemcpyDefault) return icudart_err(cudaErrorInvalidMemcpyDirection);
  if (!width || !height) return cudaSuccess;
  if (width > dpitch || width > spitch) return icudart_err(cudaErrorInvalidPitchValue);
  if (!dst || !src) return icudart_err(cudaErrorInvalidValue);
  size_t dn = extent2d(dpitch, width, height), sn = extent2d(spitch, width, height);
  if (!dn || !sn) return icudart_err(cudaErrorInvalidValue);
  if ((e = resolve_kind(dst, dn, src, sn, kind, &real))) return e;
  if (icudart_capturing(s)) return icudart_capture_memcpy2d(s, dst, dpitch, src, spitch, width, height, real);
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  ICUDART_TRACE("memcpy2DAsync %s %zux%zu (dpitch %zu spitch %zu)", kind_name(real), width, height, dpitch, spitch);
  icudart_count_copy(real, (unsigned long long)width * height);
  if (dpitch == width && spitch == width) return dispatch(s, dst, src, dn, real);
  if (real == cudaMemcpyDeviceToDevice && height > 1 && copy2d_kernel(s, dst, dpitch, src, spitch, width, height, &e) == 0) return e;
  for (size_t r = 0; r < height; r++)
    if ((e = dispatch(s, (char *)dst + r * dpitch, (const char *)src + r * spitch, width, real))) return e;
  return cudaSuccess;
}

cudaError_t cudaMemcpyAsync(void *dst, const void *src, size_t n, enum cudaMemcpyKind kind, cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  return icudart_memcpy(s, dst, src, n, (int)kind, 0);
}
// One device: peer copies are device-to-device copies on the stream, captured like any other (M5)
cudaError_t cudaMemcpyPeerAsync(void *dst, int ddev, const void *src, int sdev, size_t n, cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if (ddev != 0 || sdev != 0) return icudart_err(cudaErrorInvalidDevice);
  return icudart_memcpy(s, dst, src, n, cudaMemcpyDeviceToDevice, 0);
}
cudaError_t cudaMemcpy2DAsync(void *dst, size_t dpitch, const void *src, size_t spitch, size_t width, size_t height,
                              enum cudaMemcpyKind kind, cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  return icudart_memcpy2d(s, dst, dpitch, src, spitch, width, height, (int)kind);
}
cudaError_t cudaMemsetAsync(void *p, int v, size_t n, cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  return icudart_memset(s, p, v, n, 0);
}
cudaError_t cudaMemset(void *p, int v, size_t n) {
  cudaError_t e = icudart_enter();
  if (e || (e = icudart_capture_unsafe("cudaMemset"))) return e;
  icudart_count_sync();
  return icudart_memset(icudart_legacy_stream(), p, v, n, 1);
}
cudaError_t cudaMallocManaged(void **p, size_t n, unsigned flags) {
  (void)p; (void)n; (void)flags;
  cudaError_t e = icudart_enter();
  return e ? e : icudart_unsupported("cudaMallocManaged", "no managed memory (ggml uses it only under GGML_CUDA_ENABLE_UNIFIED_MEMORY)");
}

// ---------------------------------------------------------------------------------------------------------------------
// device queries (M12, L1)

// The dynamic shared memory one block may opt in to, as real CUDA reports it per architecture. Consumer Blackwell
// (sm_120) has 100 KB configurable and 99 KB available to one block, like Ada; 227 KB is Hopper. Measured on the 5090 by
// macuda: 131,200 bytes is accepted by the descriptor and never scheduled, which looks like a hang, not a limit.
static int optin_smem_for(int cc_major, int cc_minor) {
  if (cc_major == 9) return 232448;
  if (cc_major == 8 && cc_minor == 0) return 166912;
  if (cc_major == 12 || cc_major == 8 || cc_major == 7) return 101376;
  return 48 * 1024;
}
// Per architecture: threads and blocks per SM are the architecture's; the L2 size, bus width and clocks are NOMINAL
// (one SKU of the family: the RTX 3060, 4090 and 5090), used by callers only as heuristics.
typedef struct { int cc, threads_per_sm, blocks_per_sm, l2, bus, clock_khz, mem_khz; } arch_t;
static const arch_t g_arch[] = {
  { 86, 1536, 16, 3 << 20, 192, 1777000, 7501000 },
  { 89, 1536, 24, 72 << 20, 384, 2520000, 10501000 },
  { 120, 1536, 32, 96 << 20, 512, 2407000, 14001000 },
};
static const arch_t *arch_of(int major, int minor) {
  for (size_t i = 0; i < sizeof g_arch / sizeof g_arch[0]; i++) if (g_arch[i].cc == major * 10 + minor) return &g_arch[i];
  return &g_arch[0];
}

// The driver's description of the device, or the null device's RTX 5090 profile (TINYCUDART_NULL_PROFILE=0 turns that
// off). A driver that cannot describe a real card is an error, never a made-up card: macuda once told a planner a
// 12 GB 3060 had 32 GB this way.
static cudaError_t props(tinynv_device_props_t *p) {
  memset(p, 0, sizeof *p);
  cudaError_t e = icudart_enter();
  if (e) return e;
  tinynv_status_t rc = tinynv_device_props(icudart_dev(), p);
  if (rc != TINYNV_OK) return icudart_status(rc, 0, "describing the device");
  if (icudart_is_null_device()) {
    if (icudart_card_cc() == 120) {
      p->cc_major = 12; p->cc_minor = 0; p->sm_count = 170; p->warp_size = 32;
      if (!p->total_mem) p->total_mem = (size_t)32607 << 20;
      p->max_threads_per_block = 1024; p->max_shared_per_block = 48 * 1024; p->max_shared_per_sm = 100 * 1024;
    }
  } else if (p->cc_major == 0) {
    icudart_log("the driver named the device '%s' but reported no compute capability: it did not boot", p->name);
    return icudart_err(cudaErrorInitializationError);
  }
  return cudaSuccess;
}
// One table for every attribute this library answers. -1: not modelled.
static int attr_value(enum cudaDeviceAttr a, const tinynv_device_props_t *p, int *v) {
  const arch_t *ar = arch_of(p->cc_major, p->cc_minor);
  int lim = optin_smem_for(p->cc_major, p->cc_minor), drv = p->max_shared_per_sm ? p->max_shared_per_sm - 1024 : lim;
  switch (a) {
    case cudaDevAttrComputeCapabilityMajor: *v = p->cc_major; break;
    case cudaDevAttrComputeCapabilityMinor: *v = p->cc_minor; break;
    case cudaDevAttrMultiProcessorCount: *v = p->sm_count; break;
    case cudaDevAttrWarpSize: *v = p->warp_size ? p->warp_size : 32; break;
    case cudaDevAttrMaxThreadsPerBlock: *v = p->max_threads_per_block ? p->max_threads_per_block : 1024; break;
    case cudaDevAttrMaxSharedMemoryPerBlock: *v = p->max_shared_per_block ? p->max_shared_per_block : 48 * 1024; break;
    case cudaDevAttrMaxSharedMemoryPerBlockOptin: *v = drv < lim ? drv : lim; break;
    case cudaDevAttrMaxSharedMemoryPerMultiprocessor: *v = p->max_shared_per_sm; break;
    case cudaDevAttrMaxGridDimX: *v = 2147483647; break;
    case cudaDevAttrMaxGridDimY: case cudaDevAttrMaxGridDimZ: *v = 65535; break;
    case cudaDevAttrMaxBlockDimX: case cudaDevAttrMaxBlockDimY: *v = 1024; break;
    case cudaDevAttrMaxBlockDimZ: *v = 64; break;
    case cudaDevAttrMaxThreadsPerMultiProcessor: *v = ar->threads_per_sm; break;
    case cudaDevAttrMaxBlocksPerMultiprocessor: *v = ar->blocks_per_sm; break;
    case cudaDevAttrMaxRegistersPerBlock: case cudaDevAttrMaxRegistersPerMultiprocessor: *v = 65536; break;
    case cudaDevAttrTotalConstantMemory: *v = 65536; break;
    case cudaDevAttrReservedSharedMemoryPerBlock: *v = 1024; break;
    case cudaDevAttrTextureAlignment: *v = 512; break;
    case cudaDevAttrMaxPitch: *v = 2147483647; break;
    case cudaDevAttrClockRate: *v = ar->clock_khz; break;
    case cudaDevAttrMemoryClockRate: *v = ar->mem_khz; break;
    case cudaDevAttrGlobalMemoryBusWidth: *v = ar->bus; break;
    case cudaDevAttrL2CacheSize: *v = ar->l2; break;
    case cudaDevAttrGlobalL1CacheSupported: case cudaDevAttrLocalL1CacheSupported: case cudaDevAttrComputePreemptionSupported:
      *v = 1; break;   // properties of the hardware, not of this library
    case cudaDevAttrSingleToDoublePrecisionPerfRatio: *v = 64; break;
    case cudaDevAttrPciBusId: *v = 1; break;
    // capabilities this library does not provide: 0 (M12), whatever the hardware could do
    case cudaDevAttrUnifiedAddressing: case cudaDevAttrCanMapHostMemory: case cudaDevAttrCanUseHostPointerForRegisteredMem:
    case cudaDevAttrConcurrentKernels: case cudaDevAttrGpuOverlap: case cudaDevAttrAsyncEngineCount:
    case cudaDevAttrStreamPrioritiesSupported: case cudaDevAttrCooperativeLaunch: case cudaDevAttrIntegrated:
    case cudaDevAttrConcurrentManagedAccess: case cudaDevAttrManagedMemory: case cudaDevAttrPciDeviceId:
    case cudaDevAttrPciDomainId: case cudaDevAttrComputeMode: case cudaDevAttrEccEnabled: case cudaDevAttrTccDriver:
    case cudaDevAttrKernelExecTimeout: case cudaDevAttrHostNativeAtomicSupported: case cudaDevAttrPageableMemoryAccess:
    case cudaDevAttrIsMultiGpuBoard: case cudaDevAttrMultiGpuBoardGroupID: case cudaDevAttrMemoryPoolsSupported:
    case cudaDevAttrGPUDirectRDMASupported: case cudaDevAttrHostRegisterSupported: case cudaDevAttrClusterLaunch:
      *v = 0; break;
    default: return -1;
  }
  return 0;
}
static int attr_or(enum cudaDeviceAttr a, const tinynv_device_props_t *p) { int v = 0; attr_value(a, p, &v); return v; }

cudaError_t cudaGetDeviceProperties(struct cudaDeviceProp *d, int dev) {
  if (!d) return icudart_err(cudaErrorInvalidValue);
  tinynv_device_props_t p;
  cudaError_t e = props(&p);
  if (e) return e;
  if (dev != 0) return icudart_err(cudaErrorInvalidDevice);
  memset(d, 0, sizeof *d);
  snprintf(d->name, sizeof d->name, "%s", p.name);
  d->totalGlobalMem = p.total_mem; d->major = p.cc_major; d->minor = p.cc_minor;
  d->multiProcessorCount = attr_or(cudaDevAttrMultiProcessorCount, &p);
  d->warpSize = attr_or(cudaDevAttrWarpSize, &p);
  d->maxThreadsPerBlock = attr_or(cudaDevAttrMaxThreadsPerBlock, &p);
  d->sharedMemPerBlock = (size_t)attr_or(cudaDevAttrMaxSharedMemoryPerBlock, &p);
  d->sharedMemPerBlockOptin = (size_t)attr_or(cudaDevAttrMaxSharedMemoryPerBlockOptin, &p);
  d->sharedMemPerMultiprocessor = (size_t)attr_or(cudaDevAttrMaxSharedMemoryPerMultiprocessor, &p);
  d->reservedSharedMemPerBlock = (size_t)attr_or(cudaDevAttrReservedSharedMemoryPerBlock, &p);
  d->regsPerBlock = attr_or(cudaDevAttrMaxRegistersPerBlock, &p);
  d->regsPerMultiprocessor = attr_or(cudaDevAttrMaxRegistersPerMultiprocessor, &p);
  d->maxThreadsPerMultiProcessor = attr_or(cudaDevAttrMaxThreadsPerMultiProcessor, &p);
  d->maxBlocksPerMultiProcessor = attr_or(cudaDevAttrMaxBlocksPerMultiprocessor, &p);
  d->maxThreadsDim[0] = attr_or(cudaDevAttrMaxBlockDimX, &p); d->maxThreadsDim[1] = attr_or(cudaDevAttrMaxBlockDimY, &p);
  d->maxThreadsDim[2] = attr_or(cudaDevAttrMaxBlockDimZ, &p);
  d->maxGridSize[0] = attr_or(cudaDevAttrMaxGridDimX, &p); d->maxGridSize[1] = attr_or(cudaDevAttrMaxGridDimY, &p);
  d->maxGridSize[2] = attr_or(cudaDevAttrMaxGridDimZ, &p);
  d->totalConstMem = (size_t)attr_or(cudaDevAttrTotalConstantMemory, &p);
  d->textureAlignment = (size_t)attr_or(cudaDevAttrTextureAlignment, &p);
  d->memPitch = (size_t)attr_or(cudaDevAttrMaxPitch, &p);
  d->memoryBusWidth = attr_or(cudaDevAttrGlobalMemoryBusWidth, &p);
  d->l2CacheSize = attr_or(cudaDevAttrL2CacheSize, &p);
  d->globalL1CacheSupported = attr_or(cudaDevAttrGlobalL1CacheSupported, &p);
  d->localL1CacheSupported = attr_or(cudaDevAttrLocalL1CacheSupported, &p);
  d->computePreemptionSupported = attr_or(cudaDevAttrComputePreemptionSupported, &p);
  d->pciBusID = attr_or(cudaDevAttrPciBusId, &p);
  // unifiedAddressing, canMapHostMemory, concurrentKernels, asyncEngineCount, cooperativeLaunch, ... stay 0 (M12)
  return cudaSuccess;
}
cudaError_t cudaGetDeviceProperties_v2(struct cudaDeviceProp *d, int dev) { return cudaGetDeviceProperties(d, dev); }
cudaError_t cudaDeviceGetAttribute(int *v, enum cudaDeviceAttr a, int dev) {
  if (!v) return icudart_err(cudaErrorInvalidValue);
  tinynv_device_props_t p;
  cudaError_t e = props(&p);
  if (e) return e;
  if (dev != 0) return icudart_err(cudaErrorInvalidDevice);
  if (attr_value(a, &p, v)) {
    // refused, and said once per attribute: a library that swallows this error (CUB does) leaves no other trace
    static _Atomic unsigned char said[512];
    if ((int)a >= 0 && (int)a < 512 && !atomic_exchange(&said[(int)a], 1))
      icudart_log("cudaDeviceGetAttribute: attribute %d is not modelled; returning cudaErrorInvalidValue", (int)a);
    *v = 0;
    return icudart_err(cudaErrorInvalidValue);
  }
  return cudaSuccess;
}
cudaError_t cudaDeviceGetPCIBusId(char *buf, int len, int dev) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!buf || len <= 0) return icudart_err(cudaErrorInvalidValue);
  if (dev != 0) return icudart_err(cudaErrorInvalidDevice);
  snprintf(buf, (size_t)len, "0000:01:00.0");
  return cudaSuccess;
}
cudaError_t cudaDeviceCanAccessPeer(int *can, int a, int b) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!can) return icudart_err(cudaErrorInvalidValue);
  if (a != 0 || b != 0) return icudart_err(cudaErrorInvalidDevice);
  *can = 0;   // one device: there is no peer
  return cudaSuccess;
}
cudaError_t cudaDeviceEnablePeerAccess(int dev, unsigned flags) {
  (void)dev; (void)flags;
  cudaError_t e = icudart_enter();
  return e ? e : icudart_unsupported("cudaDeviceEnablePeerAccess", "one device, no peers");
}
// Scheduling flags say how the host waits; any wait strategy is a valid implementation of each. Mapped host memory
// (cudaDeviceMapHost) is not provided.
cudaError_t cudaSetDeviceFlags(unsigned flags) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (flags & ~(unsigned)(cudaDeviceScheduleMask | cudaDeviceMapHost | cudaDeviceLmemResizeToMax)) return icudart_err(cudaErrorInvalidValue);
  unsigned sched = flags & cudaDeviceScheduleMask;
  if (sched != cudaDeviceScheduleAuto && sched != cudaDeviceScheduleSpin && sched != cudaDeviceScheduleYield && sched != cudaDeviceScheduleBlockingSync)
    return icudart_err(cudaErrorInvalidValue);
  if (flags & cudaDeviceMapHost) return icudart_unsupported("cudaSetDeviceFlags(cudaDeviceMapHost)", "no mapped host memory");
  return cudaSuccess;
}
// The runtime version is that of the headers this library and its callers are compiled against.
cudaError_t cudaRuntimeGetVersion(int *v) {
  if (!v) return icudart_err(cudaErrorInvalidValue);
  *v = CUDART_VERSION;
  return cudaSuccess;
}
// total is the card's size; free is what the driver's allocator can still hand out. The null device has no allocator
// and answers free = total, as it presents a card.
cudaError_t cudaMemGetInfo(size_t *free_, size_t *total) {
  if (!free_ || !total) return icudart_err(cudaErrorInvalidValue);
  tinynv_device_props_t p;
  cudaError_t e = props(&p);
  if (e) return e;
  uint64_t fr = 0, tot = 0;
  tinynv_status_t r = tinynv_mem_info(icudart_dev(), &fr, &tot);
  if (r == TINYNV_ERR_NODEV && icudart_is_null_device()) fr = p.total_mem;
  else if (r != TINYNV_OK) return icudart_status(r, 0, "cudaMemGetInfo");
  if (fr > p.total_mem) fr = p.total_mem;
  *total = p.total_mem;
  *free_ = (size_t)fr;
  return cudaSuccess;
}

// ---------------------------------------------------------------------------------------------------------------------
// per-kernel attributes, occupancy and explicit launches (M4, L6, L15)

typedef struct { const void *fn; int max_dyn_smem; } fattr_t;
static pthread_mutex_t g_falock = PTHREAD_MUTEX_INITIALIZER;
static fattr_t *g_fattr; static size_t g_nfattr, g_facap;
static int dyn_smem_limit(const void *fn) {
  int v = 48 * 1024;
  pthread_mutex_lock(&g_falock);
  for (size_t i = 0; i < g_nfattr; i++) if (g_fattr[i].fn == fn) { v = g_fattr[i].max_dyn_smem; break; }
  pthread_mutex_unlock(&g_falock);
  return v;
}
cudaError_t cudaFuncSetAttribute(const void *fn, enum cudaFuncAttribute a, int value) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  const char *name;
  if (!icudart_kernel_for(fn, &name)) return icudart_err(cudaErrorInvalidDeviceFunction);
  switch (a) {
    case cudaFuncAttributeMaxDynamicSharedMemorySize: break;
    case cudaFuncAttributePreferredSharedMemoryCarveout:   // a hint: the driver sizes the carveout per launch
      return value >= -1 && value <= 100 ? cudaSuccess : icudart_err(cudaErrorInvalidValue);
    case cudaFuncAttributeClusterDimMustBeSet: case cudaFuncAttributeRequiredClusterWidth: case cudaFuncAttributeRequiredClusterHeight:
    case cudaFuncAttributeRequiredClusterDepth: case cudaFuncAttributeNonPortableClusterSizeAllowed:
    case cudaFuncAttributeClusterSchedulingPolicyPreference:
      if (value == 0) return cudaSuccess;   // the default: no cluster
      return icudart_unsupported("cudaFuncSetAttribute(cluster attributes)", "no thread-block clusters");
    default: return icudart_err(cudaErrorInvalidValue);
  }
  tinynv_device_props_t p;
  if ((e = props(&p))) return e;
  int lim = attr_or(cudaDevAttrMaxSharedMemoryPerBlockOptin, &p);
  if (value < 0 || value > lim) {
    icudart_log("cudaFuncSetAttribute: %s asks for %d bytes of dynamic shared memory, this device allows %d", name, value, lim);
    return icudart_err(cudaErrorInvalidValue);
  }
  pthread_mutex_lock(&g_falock);
  for (size_t i = 0; i < g_nfattr; i++) if (g_fattr[i].fn == fn) { g_fattr[i].max_dyn_smem = value; pthread_mutex_unlock(&g_falock); return cudaSuccess; }
  if (g_nfattr == g_facap) {
    size_t c = g_facap ? g_facap * 2 : 64;
    fattr_t *n = realloc(g_fattr, c * sizeof(*n));
    if (!n) { pthread_mutex_unlock(&g_falock); return icudart_err(cudaErrorMemoryAllocation); }
    g_fattr = n; g_facap = c;
  }
  g_fattr[g_nfattr++] = (fattr_t){ fn, value };
  pthread_mutex_unlock(&g_falock);
  return cudaSuccess;
}
cudaError_t cudaFuncGetAttributes(struct cudaFuncAttributes *a, const void *fn) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!a) return icudart_err(cudaErrorInvalidValue);
  const char *name;
  tinynv_kernel_t k = icudart_kernel_for(fn, &name);
  tinynv_kernel_info_t ki;
  memset(&ki, 0, sizeof ki);
  if (!k || tinynv_kernel_info(k, &ki) != TINYNV_OK) {
    icudart_log("cudaFuncGetAttributes: %s (%p) has no device code", name, fn);
    return icudart_err(cudaErrorInvalidDeviceFunction);
  }
  tinynv_device_props_t p;
  if ((e = props(&p))) return e;
  memset(a, 0, sizeof *a);
  // maxThreadsPerBlock is the FUNCTION's: its __launch_bounds__ capped by its registers (the driver's rule)
  a->numRegs = ki.regs; a->sharedSizeBytes = (size_t)ki.static_smem;
  a->maxThreadsPerBlock = ki.max_threads > 0 ? ki.max_threads : attr_or(cudaDevAttrMaxThreadsPerBlock, &p);
  // L15: the image's own values where the driver reports them (tinynv.h attr_reported); unreported ones stay 0 and
  // are said once
  if (ki.attr_reported & (1u << 2)) a->constSizeBytes = (size_t)ki.const_size_bytes;
  if (ki.attr_reported & (1u << 3)) a->localSizeBytes = (size_t)ki.local_size_bytes;
  a->ptxVersion = (ki.attr_reported & (1u << 5)) ? ki.ptx_version : p.cc_major * 10 + p.cc_minor;
  a->binaryVersion = p.cc_major * 10 + p.cc_minor;
  a->maxDynamicSharedSizeBytes = dyn_smem_limit(fn);
  if ((ki.attr_reported & 0x2cu) != 0x2cu) {
    static _Atomic int said;
    if (!atomic_exchange(&said, 1)) icudart_log("cudaFuncGetAttributes: the driver did not report constSizeBytes/localSizeBytes/ptxVersion for %s; reported as 0 / the card's version", name);
  }
  return cudaSuccess;
}
// a conservative occupancy model: registers, shared memory and the thread ceiling, each rounded the way the SM does
cudaError_t cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(int *n, const void *fn, int block, size_t dyn, unsigned flags) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!n || block <= 0 || block > 1024 || (flags & ~(unsigned)cudaOccupancyDisableCachingOverride)) return icudart_err(cudaErrorInvalidValue);
  const char *name;
  tinynv_kernel_t k = icudart_kernel_for(fn, &name);
  tinynv_kernel_info_t ki;
  memset(&ki, 0, sizeof ki);
  if (!k || tinynv_kernel_info(k, &ki) != TINYNV_OK) {
    *n = 0;
    icudart_log("cudaOccupancy: %s (%p) has no device code", name, fn);
    return icudart_err(cudaErrorInvalidDeviceFunction);
  }
  tinynv_device_props_t p;
  if ((e = props(&p))) return e;
  int warps = (block + 31) / 32, regs = ki.regs > 0 ? ki.regs : 8;
  int by_regs = 65536 / (regs * warps * 32), by_threads = attr_or(cudaDevAttrMaxThreadsPerMultiProcessor, &p) / (warps * 32);
  size_t smem = (size_t)ki.static_smem + dyn + 1024, per_sm = p.max_shared_per_sm ? (size_t)p.max_shared_per_sm : 100 * 1024;
  int by_smem = smem > per_sm ? 0 : (int)(per_sm / smem);
  int r = by_regs < by_threads ? by_regs : by_threads;
  if (by_smem < r) r = by_smem;
  int cap = attr_or(cudaDevAttrMaxBlocksPerMultiprocessor, &p);
  if (r > cap) r = cap;
  *n = r < 0 ? 0 : r;
  return cudaSuccess;
}

// the argument array marshalled into the constant-bank layout the cubin declares
static cudaError_t launch_args(icudart_stream_t *s, const void *fn, dim3 g, dim3 b, size_t dyn, void **args) {
  const char *name;
  tinynv_kernel_t k = icudart_kernel_for(fn, &name);
  tinynv_kernel_info_t ki;
  memset(&ki, 0, sizeof ki);
  if (!k || tinynv_kernel_info(k, &ki) != TINYNV_OK) {
    icudart_log("launch of %s (%p): no device code in this process", name, fn);
    return icudart_err(cudaErrorInvalidDeviceFunction);
  }
  if (ki.num_params < 0 || ki.num_params > 64 || (ki.num_params && !args)) return icudart_err(cudaErrorInvalidValue);
  size_t len = 0;
  for (int i = 0; i < ki.num_params; i++) {
    if (ki.params[i].offset < 0 || ki.params[i].size < 0 || !args[i]) return icudart_err(cudaErrorInvalidValue);
    size_t end = (size_t)ki.params[i].offset + (size_t)ki.params[i].size;
    if (end > 32764) return icudart_err(cudaErrorInvalidValue);
    if (end > len) len = end;
  }
  int lim = dyn_smem_limit(fn);
  if (dyn > (size_t)lim) {   // M4: refused, never truncated
    icudart_log("%s: %zu bytes of dynamic shared memory exceeds the %d the kernel opted in to (cudaFuncSetAttribute)", name, dyn, lim);
    return icudart_err(cudaErrorInvalidValue);
  }
  unsigned char *blob = calloc(1, len ? len : 1);
  if (!blob) return icudart_err(cudaErrorMemoryAllocation);
  for (int i = 0; i < ki.num_params; i++) memcpy(blob + ki.params[i].offset, args[i], (size_t)ki.params[i].size);
  cudaError_t e = icudart_launch(s, k, name, (icudart_dim3){ g.x, g.y, g.z }, (icudart_dim3){ b.x, b.y, b.z }, (unsigned)dyn, blob, len, NULL);
  free(blob);
  return e;
}
// M4: an attribute is honoured or the launch is refused. The scheduling hints are satisfied by an in-order queue: a
// kernel allowed to overlap its predecessor (programmatic serialisation) is still correct when it does not.
static cudaError_t check_attrs(const cudaLaunchConfig_t *c) {
  if (c->numAttrs && !c->attrs) return icudart_err(cudaErrorInvalidValue);
  for (unsigned i = 0; i < c->numAttrs; i++) {
    const cudaLaunchAttribute *a = &c->attrs[i];
    switch (a->id) {
      case cudaLaunchAttributeIgnore: case cudaLaunchAttributeAccessPolicyWindow: case cudaLaunchAttributeSynchronizationPolicy:
      case cudaLaunchAttributeProgrammaticStreamSerialization: case cudaLaunchAttributePriority:
      case cudaLaunchAttributeMemSyncDomainMap: case cudaLaunchAttributeMemSyncDomain:
      case cudaLaunchAttributePreferredSharedMemoryCarveout:
        break;
      case cudaLaunchAttributeCooperative:
        if (a->val.cooperative) return icudart_unsupported("cudaLaunchKernelExC(cudaLaunchAttributeCooperative)", "no grid-wide synchronisation (cudaDevAttrCooperativeLaunch is 0)");
        break;
      case cudaLaunchAttributeClusterDimension: case cudaLaunchAttributePreferredClusterDimension:
        if ((unsigned long long)a->val.clusterDim.x * a->val.clusterDim.y * a->val.clusterDim.z > 1)
          return icudart_unsupported("cudaLaunchKernelExC(cluster dimension > 1)", "no thread-block clusters");
        break;
      default:
        return icudart_unsupported("cudaLaunchKernelExC(attribute)", "an attribute this library does not honour");
    }
  }
  return cudaSuccess;
}
cudaError_t cudaLaunchKernelExC(const cudaLaunchConfig_t *c, const void *fn, void **args) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!c) return icudart_err(cudaErrorInvalidValue);
  icudart_stream_t *s;
  if ((e = check_attrs(c)) || (e = icudart_stream(c->stream, &s))) return e;
  return launch_args(s, fn, c->gridDim, c->blockDim, c->dynamicSmemBytes, args);
}
cudaError_t cudaLaunchCooperativeKernel(const void *fn, dim3 g, dim3 b, void **args, size_t smem, cudaStream_t s) {
  (void)fn; (void)g; (void)b; (void)args; (void)smem; (void)s;
  cudaError_t e = icudart_enter();
  return e ? e : icudart_unsupported("cudaLaunchCooperativeKernel", "no grid-wide synchronisation (cudaDevAttrCooperativeLaunch is 0)");
}
