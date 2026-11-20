// shim/cudart/icudart.h - what the cudart files (cudart.c, cudart_api.c, graph.c, fatbin.c) and the cuBLAS shim
// (shim/cublas/cublas.c) share. Nothing here is CUDA API: every name is icudart_* and hidden (audit E/F L14), so the
// archives export only the cuda* / cublas* / __cuda* surface.
// New file (no macuda origin). It replaces the extern lines macuda repeated in each file (cudart_api.c:26-48,
// graph.c:28-33, cublas.c:16-29) with one declaration each, and carries the state the audit asked to make per thread or
// once-initialised (E/F H1, H4, M9, M10).
#ifndef ICUDART_H
#define ICUDART_H
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <cuda_runtime_api.h>
#include "tinynv.h"

#define ICUDART_HIDDEN __attribute__((visibility("hidden")))
#define ICUDART_PRINTF(a, b) __attribute__((format(printf, a, b)))

// --- init (cudart.c). pthread_once; afterwards the device and the default stream never change. ---
// cudaSuccess, or the reason there is no device (cudaErrorNoDevice, cudaErrorInitializationError). Records nothing.
ICUDART_HIDDEN cudaError_t icudart_init(void);
ICUDART_HIDDEN tinynv_device_t icudart_dev(void);   // NULL when there is no device
ICUDART_HIDDEN unsigned icudart_card_cc(void);      // 86, 89, 120; 120 for the null device's profile; 0 unknown
ICUDART_HIDDEN int icudart_is_null_device(void);

// --- the error state (cudart.c; audit H1) ---
// Every entry point that does work starts with icudart_enter(): init, then the sticky error. A non-success return is
// already recorded as the calling thread's last error.
ICUDART_HIDDEN cudaError_t icudart_enter(void);
// Record e as the calling thread's last error when it is not cudaSuccess, and return it. A success never clears it.
ICUDART_HIDDEN cudaError_t icudart_err(cudaError_t e);
// The driver's status as a CUDA error (one table for every file, audit M3), recorded, with the driver's own words on
// stderr. `exec` says whether the call put work on the card or waited for it: there TINYNV_ERR_DRIVER means the
// queue's state is unknown, which is latched as the process's sticky error (cudaErrorLaunchFailure), as CUDA does.
// Any failure while the driver reports the device lost (tinynv_device_lost) is that sticky error too, whatever the call.
ICUDART_HIDDEN cudaError_t icudart_status(tinynv_status_t st, int exec, const char *what);
ICUDART_HIDDEN cudaError_t icudart_sticky(void);
ICUDART_HIDDEN void icudart_set_sticky(cudaError_t e, const char *why);
// An entry point this library does not implement: logged once per name, cudaErrorNotSupported recorded and returned.
ICUDART_HIDDEN cudaError_t icudart_unsupported(const char *api, const char *why);
ICUDART_HIDDEN void icudart_log(const char *fmt, ...) ICUDART_PRINTF(1, 2);
ICUDART_HIDDEN int icudart_trace_on(void);
#define ICUDART_TRACE(...) do { if (icudart_trace_on()) { fprintf(stderr, "[trace] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

// --- streams (cudart_api.c). cudaStream_t is a pointer to one of these, or one of CUDA's three magic values. ---
#define ICUDART_STREAM_MAGIC 0x69437354u   // "iCsT"
typedef struct icudart_stream {
  uint32_t magic;
  tinynv_stream_t nv;
  unsigned flags;     // cudaStreamDefault (blocking: ordered with the legacy stream) or cudaStreamNonBlocking
  int legacy;         // CUDA's legacy default stream (handle 0 and cudaStreamLegacy)
  int per_thread;     // a thread's cudaStreamPerThread
  struct icudart_capture *cap;   // the capture running on this stream (graph.c, under its lock), or NULL
} icudart_stream_t;
// Resolve a handle: 0 and cudaStreamLegacy are the legacy stream, cudaStreamPerThread the calling thread's own stream
// (made on first use), anything else must be a stream cudaStreamCreate* made and not yet destroyed. Never dereferences
// a handle it did not make: an unknown one is cudaErrorInvalidResourceHandle (recorded).
ICUDART_HIDDEN cudaError_t icudart_stream(cudaStream_t s, icudart_stream_t **out);
ICUDART_HIDDEN icudart_stream_t *icudart_legacy_stream(void);

// --- device allocations (cudart.c; audit H3). The driver keeps the table (tinynv_ptr_kind); the runtime asks it. ---
enum { ICUDART_PTR_HOST = TINYNV_PTR_HOST, ICUDART_PTR_DEVICE = TINYNV_PTR_DEVICE, ICUDART_PTR_BAD = TINYNV_PTR_BAD };
// What [p, p+n) is: DEVICE when it lies inside one live device allocation, HOST when it touches none, BAD when it
// starts inside one and runs past its end (or wraps). n == 0 is treated as 1. Before init: HOST (nothing allocated).
ICUDART_HIDDEN int icudart_ptr_kind(const void *p, size_t n);
ICUDART_HIDDEN cudaError_t icudart_dev_alloc(size_t n, void **out);   // recorded on failure
ICUDART_HIDDEN cudaError_t icudart_dev_free(void *p);                 // p must be an allocation's base

// --- copies and fills (cudart_api.c; audit H3). The one implementation behind every memcpy entry point. ---
// sync: wait for the stream afterwards and return what the wait says (audit M3: the sync result was dropped).
ICUDART_HIDDEN cudaError_t icudart_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind, int sync);
ICUDART_HIDDEN cudaError_t icudart_memset(icudart_stream_t *s, void *p, int v, size_t n, int sync);
ICUDART_HIDDEN cudaError_t icudart_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src, size_t spitch,
                                           size_t width, size_t height, int kind);
ICUDART_HIDDEN cudaError_t icudart_sync(icudart_stream_t *s);

// --- launches (cudart.c) ---
typedef struct { unsigned x, y, z; } icudart_dim3;
// Check a launch's geometry against the device, as CUDA does before anything is queued: cudaErrorInvalidConfiguration.
ICUDART_HIDDEN cudaError_t icudart_check_geometry(icudart_dim3 g, icudart_dim3 b);
// Every kernel launch the library issues: geometry checked, traced (TINYCUDART_TRACE=1: "launch NAME grid=(..) block=(..)"
// then `detail`, or smem and parameter size when it is NULL), then into the stream's capture when one is running, else
// to the driver.
ICUDART_HIDDEN cudaError_t icudart_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                         icudart_dim3 b, unsigned dyn_smem, const void *params, size_t plen, const char *detail);
// The driver call alone (no capture, no trace), for graph replay and the runtime's own copy kernel.
ICUDART_HIDDEN cudaError_t icudart_launch_now(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                             icudart_dim3 b, unsigned dyn_smem, const void *params, size_t plen);
ICUDART_HIDDEN tinynv_kernel_t icudart_kernel_for(const void *hostfun, const char **name);
// One of the runtime's own kernels (copy1d, copy2d, keepalive, gemm), embedded per architecture.
ICUDART_HIDDEN int icudart_internal_cubin(const char *what, const unsigned char *blob, size_t len, const void **cubin, size_t *n);

// --- fatbin.c (audit M1): bounded readers of the device code a program embeds ---
// The image for this card out of a fatbin or of ELF images laid end to end. 0 found, -1 no image, -2 several and none
// for this card (or the card is unknown).
ICUDART_HIDDEN int icudart_pick_image(const void *blob, size_t len, unsigned cc, const void **out, size_t *out_len, unsigned *n_out);
// The device code behind the pointer clang passes to __cudaRegisterFatBinary. Same returns as above; -1 also for NULL
// and for anything that is neither clang's wrapper, a fatbin nor an ELF.
ICUDART_HIDDEN int icudart_extract_cubin(const void *fat, unsigned cc, const void **out, size_t *out_len, unsigned *n_out);
// (The kernel names a cubin carries come from the driver: tinynv_module_kernel_count / _name on the loaded module.)

// --- graph.c: stream capture (audit M5) ---
struct icudart_capture;
// 1 when a capture is running on s. Cheap when no capture runs anywhere.
ICUDART_HIDDEN int icudart_capturing(icudart_stream_t *s);
ICUDART_HIDDEN cudaError_t icudart_capture_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                                 icudart_dim3 b, unsigned smem, const void *params, size_t plen);
ICUDART_HIDDEN cudaError_t icudart_capture_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind);
ICUDART_HIDDEN cudaError_t icudart_capture_memset(icudart_stream_t *s, void *p, int v, size_t n);
ICUDART_HIDDEN cudaError_t icudart_capture_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src,
                                                   size_t spitch, size_t width, size_t height, int kind);
// Before work on the legacy stream: a capture on a blocking stream would have to absorb it (CUDA's implicit
// synchronisation), so it is refused with cudaErrorStreamCaptureImplicit and that capture is invalidated.
ICUDART_HIDDEN cudaError_t icudart_capture_legacy_work(void);
// Before a call CUDA calls "potentially unsafe" during capture (allocation, free, synchronous copies): refused with
// cudaErrorStreamCaptureUnsupported while a Global-mode capture runs anywhere or a ThreadLocal one on this thread.
ICUDART_HIDDEN cudaError_t icudart_capture_unsafe(const char *api);
// A wait for s (stream or device synchronise): refused while s, or for a device synchronise any stream, is capturing.
ICUDART_HIDDEN cudaError_t icudart_capture_sync(icudart_stream_t *s, int whole_device);
// Events: the capture an event was last recorded in (0 none), so a wait can tell a join from an outside dependency.
ICUDART_HIDDEN unsigned long icudart_capture_id(icudart_stream_t *s);
ICUDART_HIDDEN int icudart_capture_active(unsigned long id);   // that capture is still running
ICUDART_HIDDEN cudaError_t icudart_capture_wait(icudart_stream_t *s, unsigned long event_capture);
ICUDART_HIDDEN void icudart_graph_stats(void);

// --- the pinned host pool (hostpool.c) ---
#include "hostpool.h"

// --- counters (cudart.c; audit M10: atomics). TINYCUDART_STATS=1 prints them at exit. ---
ICUDART_HIDDEN void icudart_count_launch(void);
ICUDART_HIDDEN void icudart_count_copy(int kind, unsigned long long n);
ICUDART_HIDDEN void icudart_count_sync(void);
#endif
