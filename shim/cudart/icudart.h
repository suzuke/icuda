// New file (no macuda origin). It replaces the extern lines macuda repeated in each file (cudart_api.c:26-48,
// graph.c:28-33, cublas.c:16-29) with one declaration each
#ifndef ICUDART_H
#define ICUDART_H
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <cuda_runtime_api.h>
#include "tinynv.h"

#define ICUDART_HIDDEN __attribute__((visibility("hidden")))
#define ICUDART_PRINTF(a, b) __attribute__((format(printf, a, b)))


ICUDART_HIDDEN cudaError_t icudart_init(void);
ICUDART_HIDDEN tinynv_device_t icudart_dev(void);
ICUDART_HIDDEN unsigned icudart_card_cc(void);
ICUDART_HIDDEN int icudart_is_null_device(void);


ICUDART_HIDDEN cudaError_t icudart_enter(void);

ICUDART_HIDDEN cudaError_t icudart_err(cudaError_t e);


ICUDART_HIDDEN cudaError_t icudart_status(tinynv_status_t st, int exec, const char *what);
ICUDART_HIDDEN cudaError_t icudart_sticky(void);
ICUDART_HIDDEN void icudart_set_sticky(cudaError_t e, const char *why);

ICUDART_HIDDEN cudaError_t icudart_unsupported(const char *api, const char *why);
ICUDART_HIDDEN void icudart_log(const char *fmt, ...) ICUDART_PRINTF(1, 2);
ICUDART_HIDDEN int icudart_trace_on(void);
#define ICUDART_TRACE(...) do { if (icudart_trace_on()) { fprintf(stderr, "[trace] " __VA_ARGS__); fputc('\n', stderr); } } while (0)


#define ICUDART_STREAM_MAGIC 0x69437354u
typedef struct icudart_stream {
  uint32_t magic;
  tinynv_stream_t nv;
  unsigned flags;
  int legacy;
  int per_thread;
  struct icudart_capture *cap;
} icudart_stream_t;


ICUDART_HIDDEN cudaError_t icudart_stream(cudaStream_t s, icudart_stream_t **out);
ICUDART_HIDDEN icudart_stream_t *icudart_legacy_stream(void);


enum { ICUDART_PTR_HOST = TINYNV_PTR_HOST, ICUDART_PTR_DEVICE = TINYNV_PTR_DEVICE, ICUDART_PTR_BAD = TINYNV_PTR_BAD };


ICUDART_HIDDEN int icudart_ptr_kind(const void *p, size_t n);
ICUDART_HIDDEN cudaError_t icudart_dev_alloc(size_t n, void **out);
ICUDART_HIDDEN cudaError_t icudart_dev_free(void *p);


ICUDART_HIDDEN cudaError_t icudart_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind, int sync);
ICUDART_HIDDEN cudaError_t icudart_symbol(const void *sym, uint64_t *base, size_t *size);
ICUDART_HIDDEN cudaError_t icudart_memset(icudart_stream_t *s, void *p, int v, size_t n, int sync);
ICUDART_HIDDEN cudaError_t icudart_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src, size_t spitch,
                                           size_t width, size_t height, int kind);
ICUDART_HIDDEN cudaError_t icudart_sync(icudart_stream_t *s);


typedef struct { unsigned x, y, z; } icudart_dim3;

ICUDART_HIDDEN cudaError_t icudart_check_geometry(icudart_dim3 g, icudart_dim3 b);


ICUDART_HIDDEN cudaError_t icudart_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                         icudart_dim3 b, unsigned dyn_smem, const void *params, size_t plen, const char *detail);

ICUDART_HIDDEN cudaError_t icudart_launch_now(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                             icudart_dim3 b, unsigned dyn_smem, const void *params, size_t plen);
ICUDART_HIDDEN tinynv_kernel_t icudart_kernel_for(const void *hostfun, const char **name);

ICUDART_HIDDEN int icudart_internal_cubin(const char *what, const unsigned char *blob, size_t len, const void **cubin, size_t *n);


ICUDART_HIDDEN int icudart_pick_image(const void *blob, size_t len, unsigned cc, const void **out, size_t *out_len, unsigned *n_out);


ICUDART_HIDDEN int icudart_extract_cubin(const void *fat, unsigned cc, const void **out, size_t *out_len, unsigned *n_out);


struct icudart_capture;

ICUDART_HIDDEN int icudart_capturing(icudart_stream_t *s);
ICUDART_HIDDEN cudaError_t icudart_capture_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g,
                                                 icudart_dim3 b, unsigned smem, const void *params, size_t plen);
ICUDART_HIDDEN cudaError_t icudart_capture_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind);
ICUDART_HIDDEN cudaError_t icudart_capture_memset(icudart_stream_t *s, void *p, int v, size_t n);
ICUDART_HIDDEN cudaError_t icudart_capture_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src,
                                                   size_t spitch, size_t width, size_t height, int kind);


ICUDART_HIDDEN cudaError_t icudart_capture_legacy_work(void);


ICUDART_HIDDEN cudaError_t icudart_capture_unsafe(const char *api);

ICUDART_HIDDEN cudaError_t icudart_capture_sync(icudart_stream_t *s, int whole_device);

ICUDART_HIDDEN unsigned long icudart_capture_id(icudart_stream_t *s);
ICUDART_HIDDEN int icudart_capture_active(unsigned long id);
ICUDART_HIDDEN cudaError_t icudart_capture_wait(icudart_stream_t *s, unsigned long event_capture);
ICUDART_HIDDEN void icudart_graph_stats(void);


#include "hostpool.h"


ICUDART_HIDDEN void icudart_count_launch(void);
ICUDART_HIDDEN void icudart_count_copy(int kind, unsigned long long n);
ICUDART_HIDDEN void icudart_count_sync(void);
#endif
