// shim/cublas/cublas.c - the cuBLAS (and cuBLASLt) entry points ggml-cuda calls, over the GEMM kernels in gemm.cu
// launched through the cudart shim (so a GEMM is captured, traced and stream-ordered exactly as a ggml kernel is).
// Origin: macuda cuda-shim/libtinycublas/cublas.c @ 4dfe821. Audit E/F row "libtinycublas/cublas.c": fix (H2, H5, M6,
// M10; also M7's host guard, L8, L12, L13, L14).
// Port:
//   H2   cublasSetStream stores the caller's handle; every GEMM resolves it through the runtime (icudart_stream), so 0 and
//        cudaStreamLegacy are the legacy stream and cudaStreamPerThread is the calling thread's own stream. An unknown
//        handle is refused (CUBLAS_STATUS_INVALID_VALUE at SetStream), never handed to the driver as a stream.
//   H5   every GEMM is checked against cuBLAS's contract before anything is launched: transa/transb in {N, T, C}; m, n,
//        k, batch >= 0; lda >= max(1, transa==N ? m : k), ldb >= max(1, transb==N ? k : n), ldc >= max(1, m); alpha and
//        beta not NULL. Then every operand's extent, (cols-1)*ld + rows elements (batched: plus (batch-1)*stride), must
//        lie inside one device allocation the runtime made. Any failure is CUBLAS_STATUS_INVALID_VALUE with no driver
//        call. A NULL handle is CUBLAS_STATUS_NOT_INITIALIZED. m == 0 or n == 0 (or batch 0) is a successful no-op.
//   M6   f32 GEMMs run on TF32 tensor cores only when asked: compute type 32F_FAST_TF32 / FAST_16F / FAST_16BF, or
//        compute type 32F (cublasSgemm*) with CUBLAS_TF32_TENSOR_OP_MATH. CUBLAS_DEFAULT_MATH, PEDANTIC and
//        COMPUTE_32F_PEDANTIC take the scalar f32 kernel (full-precision products). cublasSetMathMode validates its mode.
//   M7   (host guard) the scalar kernel in the committed cubins indexes with int; until they are rebuilt from the fixed
//        gemm.cu, a scalar GEMM with an operand past INT_MAX elements is refused NOT_SUPPORTED instead of wrapping.
//   M10  the kernel cache is loaded once (pthread_once) and read under a lock; split-K counters are atomic; each handle
//        has a mutex, so one handle used from several threads in turn is safe.
//   L12  a split-K launch that fails leaves its counters in an unknown state: they are zeroed again, on the stream,
//        before the handle's next split GEMM.
//   L13  cublasCreate checks its allocation and frees the handle when it fails.
//   cublasSetWorkspace records the workspace after checking it is device memory of the given size, 256-byte aligned.
//   cuBLASLt: handle and descriptor create/set/destroy are real; the heuristic offers no algorithm and cublasLtMatmul
//   refuses (both said once). ggml's FP8 path falls back on that answer.
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <cublas_v2.h>
#include <cublasLt.h>
#include "icudart.h"

#define ICUBLAS_HIDDEN __attribute__((visibility("hidden")))

static void blas_log(const char *fmt, ...) ICUDART_PRINTF(1, 2);
static void blas_log(const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  fprintf(stderr, "[icublas] %s\n", buf);
}
// an entry point (or a case of one) this library does not implement: said once per name
static cublasStatus_t blas_unsupported(const char *what) {
  static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
  static const char *said[32]; static int nsaid;
  int first = 1;
  pthread_mutex_lock(&lk);
  for (int i = 0; i < nsaid; i++) if (said[i] == what || !strcmp(said[i], what)) first = 0;
  if (first && nsaid < 32) said[nsaid++] = what;
  pthread_mutex_unlock(&lk);
  if (first) blas_log("%s is not supported by iCuda; returning CUBLAS_STATUS_NOT_SUPPORTED", what);
  return CUBLAS_STATUS_NOT_SUPPORTED;
}

// ---------------------------------------------------------------------------------------------------------------------
// the GEMM cubin (shim/shim.mk embeds it per architecture)

extern unsigned char icublas_cubin_gemm[];   // xxd -i output
extern unsigned int icublas_cubin_gemm_len;
static pthread_once_t g_mod_once = PTHREAD_ONCE_INIT;
static tinynv_module_t g_mod;
static pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static struct { const char *name; tinynv_kernel_t k; } g_kcache[48];
static void load_module(void) {
  const void *c; size_t n;
  if (icudart_init() != cudaSuccess) return;
  if (icudart_internal_cubin("gemm", icublas_cubin_gemm, icublas_cubin_gemm_len, &c, &n) || tinynv_module_load(icudart_dev(), c, n, &g_mod) != TINYNV_OK) {
    blas_log("the GEMM cubin failed to load (%s); every GEMM returns CUBLAS_STATUS_NOT_INITIALIZED", tinynv_last_error());
    g_mod = NULL;
  }
}
// any kernel in the embedded cubin, resolved once; NULL when it is not there
static tinynv_kernel_t kernel(const char *name) {
  pthread_once(&g_mod_once, load_module);
  if (!g_mod) return NULL;
  tinynv_kernel_t k = NULL;
  pthread_mutex_lock(&g_klock);
  int i = 0;
  for (; i < 48 && g_kcache[i].name; i++) if (!strcmp(g_kcache[i].name, name)) { k = g_kcache[i].k; break; }
  if (i < 48 && !g_kcache[i].name) {
    if (tinynv_get_kernel(g_mod, name, &k) != TINYNV_OK) { blas_log("%s is not in the GEMM cubin", name); k = NULL; }
    g_kcache[i].name = name; g_kcache[i].k = k;
  }
  pthread_mutex_unlock(&g_klock);
  return k;
}
static const char *const tc2_names[2][8] = {
  { "tinyblas_gemm_f16_tc2_nn", "tinyblas_gemm_f16_tc2_nt", "tinyblas_gemm_f16_tc2_tn", "tinyblas_gemm_f16_tc2_tt",
    "tinyblas_gemm_f16_tc2s_nn", "tinyblas_gemm_f16_tc2s_nt", "tinyblas_gemm_f16_tc2s_tn", "tinyblas_gemm_f16_tc2s_tt" },
  { "tinyblas_gemm_bf16_tc2_nn", "tinyblas_gemm_bf16_tc2_nt", "tinyblas_gemm_bf16_tc2_tn", "tinyblas_gemm_bf16_tc2_tt",
    "tinyblas_gemm_bf16_tc2s_nn", "tinyblas_gemm_bf16_tc2s_nt", "tinyblas_gemm_bf16_tc2s_tn", "tinyblas_gemm_bf16_tc2s_tt" } };
static const char *const tc2k_names[2][4] = {
  { "tinyblas_gemm_f16_tc2k_nn", "tinyblas_gemm_f16_tc2k_nt", "tinyblas_gemm_f16_tc2k_tn", "tinyblas_gemm_f16_tc2k_tt" },
  { "tinyblas_gemm_bf16_tc2k_nn", "tinyblas_gemm_bf16_tc2k_nt", "tinyblas_gemm_bf16_tc2k_tn", "tinyblas_gemm_bf16_tc2k_tt" } };

// knobs, read once (macuda's names): TINYCUBLAS_SPLITK=0, TINYCUBLAS_GEMM=v1, TINYCUBLAS_TC=0
static int knob(const char *name, const char *off) { const char *e = getenv(name); return !(e && !strcmp(e, off)); }
static pthread_once_t g_knob_once = PTHREAD_ONCE_INIT;
static int g_splitk_on, g_tc2_on, g_tc_on;
static void read_knobs(void) { g_splitk_on = knob("TINYCUBLAS_SPLITK", "0"); g_tc2_on = knob("TINYCUBLAS_GEMM", "v1"); g_tc_on = knob("TINYCUBLAS_TC", "0"); }
static int splitk_enabled(void) { pthread_once(&g_knob_once, read_knobs); return g_splitk_on; }
static int tc2_enabled(void) { pthread_once(&g_knob_once, read_knobs); return g_tc2_on; }
static int tc_enabled(void) { pthread_once(&g_knob_once, read_knobs); return g_tc_on; }

// ---------------------------------------------------------------------------------------------------------------------
// handles

// SPLIT-K (macuda B, 2026-09-23). A decode GEMM with n <= 64 has one block row; the k-loop is cut into S slices and the
// last block of each tile sums them. The workspace and counters are per handle and made at the handle's first splitting
// GEMM. Several streams may use one handle in turn; the per-handle mutex orders the host side, and the driver runs every
// stream on one queue, so slices of two GEMMs never interleave on the card (macuda's scope note: a driver that ran
// streams concurrently would need the workspace keyed per (handle, stream)).
#define SPLITK_WS_BYTES (8u << 20)
#define SPLITK_CNT_N 16384u
#define HANDLE_MAGIC 0x69436248u
struct icublas_handle {
  uint32_t magic;
  pthread_mutex_t lock;
  cudaStream_t stream;   // as the caller gave it; resolved at each GEMM (H2)
  cublasMath_t math;
  void *ws, *cnt;        // split-K, device allocations from the runtime's registry
  int ws_refused, cnt_dirty;
  void *user_ws; size_t user_ws_n;   // cublasSetWorkspace's buffer (recorded; the kernels here need none)
};
typedef struct icublas_handle handle_t;
static _Atomic unsigned g_splitk_ws_allocs;
ICUBLAS_HIDDEN unsigned icublas_splitk_ws_allocs(void) { return atomic_load(&g_splitk_ws_allocs); }

// The plan is a pure function of the shape: the number of k-slices, 1 = do not split.
ICUBLAS_HIDDEN int icublas_splitk_plan(int m, int n, int k, int batch) {
  if (m <= 0 || n <= 0 || k <= 0 || batch <= 0) return 1;
  long long gx = (m + 63LL) / 64, gy = (n + 63LL) / 64;
  if (gy != 1) return 1;
  int S = 1;
  while (gx * S < 170 && S < 16) S *= 2;
  while (S > 1 && k < 128 * S) S /= 2;
  if (S == 1) return 1;
  if ((long long)batch * S * gx * gy * 64 * 64 * 4 > SPLITK_WS_BYTES || batch * gx * gy > SPLITK_CNT_N || (long long)batch * S > 65535) return 1;
  return S;
}
// caller holds h->lock. 0, or -1 when this handle does not split.
static int splitk_workspace(handle_t *h, icudart_stream_t *s) {
  if (h->ws_refused) return -1;
  if (!h->ws) {
    if (icudart_dev_alloc(SPLITK_WS_BYTES, &h->ws) || icudart_dev_alloc(SPLITK_CNT_N * 4, &h->cnt)) {
      blas_log("split-K workspace refused at the first splitting GEMM; this handle does not split");
      if (h->ws) icudart_dev_free(h->ws);
      h->ws = NULL; h->ws_refused = 1;
      return -1;
    }
    h->cnt_dirty = 1;
    atomic_fetch_add(&g_splitk_ws_allocs, 1);
  }
  // the counters are zeroed on the handle's stream ahead of the GEMM (recorded with it under a capture); afterwards each
  // split GEMM leaves them at zero, unless it failed (L12)
  if (h->cnt_dirty) {
    if (icudart_memset(s, h->cnt, 0, SPLITK_CNT_N * 4, 0)) return -1;
    h->cnt_dirty = 0;
  }
  return 0;
}

cublasStatus_t cublasCreate_v2(cublasHandle_t *out) {
  if (!out) return CUBLAS_STATUS_INVALID_VALUE;
  *out = NULL;
  if (icudart_init() != cudaSuccess || !kernel("tinyblas_gemm_f32")) return CUBLAS_STATUS_NOT_INITIALIZED;
  handle_t *h = calloc(1, sizeof(*h));
  if (!h) return CUBLAS_STATUS_ALLOC_FAILED;
  h->magic = HANDLE_MAGIC;
  h->math = CUBLAS_DEFAULT_MATH;
  pthread_mutex_init(&h->lock, NULL);
  *out = (cublasHandle_t)h;
  return CUBLAS_STATUS_SUCCESS;
}
static handle_t *H(cublasHandle_t p) { handle_t *h = (handle_t *)p; return h && h->magic == HANDLE_MAGIC ? h : NULL; }
cublasStatus_t cublasDestroy_v2(cublasHandle_t p) {
  handle_t *h = H(p);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  if (h->ws) icudart_dev_free(h->ws);
  if (h->cnt) icudart_dev_free(h->cnt);
  h->magic = 0;
  pthread_mutex_destroy(&h->lock);
  free(h);
  return CUBLAS_STATUS_SUCCESS;
}
cublasStatus_t cublasSetStream_v2(cublasHandle_t p, cudaStream_t s) {
  handle_t *h = H(p);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  icudart_stream_t *rs;
  if (icudart_stream(s, &rs) != cudaSuccess) return CUBLAS_STATUS_INVALID_VALUE;
  pthread_mutex_lock(&h->lock);
  h->stream = s;
  pthread_mutex_unlock(&h->lock);
  return CUBLAS_STATUS_SUCCESS;
}
cublasStatus_t cublasSetMathMode(cublasHandle_t p, cublasMath_t m) {
  handle_t *h = H(p);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  unsigned base = (unsigned)m & ~(unsigned)CUBLAS_MATH_DISALLOW_REDUCED_PRECISION_REDUCTION;
  if (base != CUBLAS_DEFAULT_MATH && base != CUBLAS_TENSOR_OP_MATH && base != CUBLAS_PEDANTIC_MATH && base != CUBLAS_TF32_TENSOR_OP_MATH)
    return CUBLAS_STATUS_INVALID_VALUE;
  pthread_mutex_lock(&h->lock);
  h->math = m;
  pthread_mutex_unlock(&h->lock);
  return CUBLAS_STATUS_SUCCESS;
}
cublasStatus_t cublasSetWorkspace_v2(cublasHandle_t p, void *ws, size_t n) {
  handle_t *h = H(p);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  if (n && (!ws || ((uintptr_t)ws & 255) || icudart_ptr_kind(ws, n) != ICUDART_PTR_DEVICE)) return CUBLAS_STATUS_INVALID_VALUE;
  pthread_mutex_lock(&h->lock);
  h->user_ws = n ? ws : NULL; h->user_ws_n = n;
  pthread_mutex_unlock(&h->lock);
  return CUBLAS_STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------------------------------------------------
// the contract (H5) and the type contract

static int dtype_code(cudaDataType t) { return t == CUDA_R_32F ? 0 : t == CUDA_R_16F ? 1 : t == CUDA_R_16BF ? 2 : -1; }
static int dsize(int code) { return code == 0 ? 4 : 2; }
// The combinations cuBLAS documents for cublasGemmEx (cuBLAS Library docs, "cublasGemmEx", table of compute type x
// Atype/Btype x Ctype; the same table applies to the batched forms), restricted to the real types this shim has kernels
// for. shim/docs/gemm-types.md lists it. Every kernel accumulates in f32; alpha/beta are read in the scale type.
//   COMPUTE_16F, 16F_PEDANTIC                     f16 x f16 -> f16                      (scalars half)
//   COMPUTE_32F, 32F_PEDANTIC                     f16 x f16 -> f16 or f32; bf16 x bf16 -> bf16 or f32; f32 x f32 -> f32
//   COMPUTE_32F_FAST_16F, _FAST_16BF, _FAST_TF32  f32 x f32 -> f32                      (scalars float)
// Everything else (int8, complex, f64, mixed A/B, an f32 product into a 16-bit C, f16 <-> bf16) is NOT_SUPPORTED.
static int type_contract(cudaDataType At, cudaDataType Bt, cudaDataType Ct, cublasComputeType_t ct, int *in, int *out) {
  *in = dtype_code(At); *out = dtype_code(Ct);
  if (*in < 0 || *out < 0 || dtype_code(Bt) != *in) return -1;
  int c32 = ct == CUBLAS_COMPUTE_32F || ct == CUBLAS_COMPUTE_32F_PEDANTIC;
  int c16 = ct == CUBLAS_COMPUTE_16F || ct == CUBLAS_COMPUTE_16F_PEDANTIC;
  int fast = ct == CUBLAS_COMPUTE_32F_FAST_TF32 || ct == CUBLAS_COMPUTE_32F_FAST_16F || ct == CUBLAS_COMPUTE_32F_FAST_16BF;
  if (*in == 0) return (c32 || fast) && *out == 0 ? 0 : -1;
  if (*in == 1) return (c32 && (*out == 0 || *out == 1)) || (c16 && *out == 1) ? 0 : -1;
  return c32 && (*out == 0 || *out == 2) ? 0 : -1;
}
// a refusal of the type table, logged once
static cublasStatus_t types_refused(void) {
  return blas_unsupported("a GemmEx / GemmStridedBatchedEx / GemmBatchedEx type combination outside cuBLAS's table for the f32, "
                          "f16 and bf16 kernels here (shim/docs/gemm-types.md)");
}
static float half_bits_to_float(uint16_t h) {
  uint32_t sign = (uint32_t)(h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu, f;
  if (exp == 0) {
    if (man == 0) f = sign << 31;
    else { int e = -1; do { e++; man <<= 1; } while (!(man & 0x400u)); man &= 0x3ffu; f = (sign << 31) | ((uint32_t)(127 - 15 + 1 - e) << 23) | (man << 13); }
  } else if (exp == 0x1f) f = (sign << 31) | (0xffu << 23) | (man << 13);
  else f = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
  float o; memcpy(&o, &f, 4); return o;
}
static float scalar_of(const void *p, cublasComputeType_t ct) {
  if (ct == CUBLAS_COMPUTE_16F || ct == CUBLAS_COMPUTE_16F_PEDANTIC) { uint16_t v; memcpy(&v, p, 2); return half_bits_to_float(v); }
  float v; memcpy(&v, p, 4); return v;
}

typedef struct {
  cublasOperation_t ta, tb;
  int m, n, k, lda, ldb, ldc, batch;
  long long sA, sB, sC;   // element strides (strided batches)
  int in, out;            // dtype codes
} gemm_t;
static int op_ok(cublasOperation_t o) { return o == CUBLAS_OP_N || o == CUBLAS_OP_T || o == CUBLAS_OP_C; }
static int max1(int v) { return v > 1 ? v : 1; }
// The arguments alone (no memory looked at): 0, or CUBLAS_STATUS_INVALID_VALUE.
static cublasStatus_t check_args(const gemm_t *g, const void *alpha, const void *beta) {
  if (!op_ok(g->ta) || !op_ok(g->tb) || g->m < 0 || g->n < 0 || g->k < 0 || g->batch < 0 || !alpha || !beta ||
      g->lda < max1(g->ta == CUBLAS_OP_N ? g->m : g->k) || g->ldb < max1(g->tb == CUBLAS_OP_N ? g->k : g->n) || g->ldc < max1(g->m))
    return CUBLAS_STATUS_INVALID_VALUE;
  return CUBLAS_STATUS_SUCCESS;
}
// elements spanned by a rows x cols column-major matrix with leading dimension ld, plus (batch-1)*stride; -1 on overflow
// or a negative stride between batch elements. 0 when the matrix is empty.
static long long extent(long long rows, long long cols, long long ld, int batch, long long stride) {
  long long e, t;
  if (!rows || !cols || !batch) return 0;
  if (__builtin_mul_overflow(cols - 1, ld, &e) || __builtin_add_overflow(e, rows, &e)) return -1;
  if (batch > 1 && (stride < 0 || __builtin_mul_overflow((long long)batch - 1, stride, &t) || __builtin_add_overflow(e, t, &e))) return -1;
  return e;
}
static long long extent_A(const gemm_t *g, int batch, long long st) { return extent(g->ta == CUBLAS_OP_N ? g->m : g->k, g->ta == CUBLAS_OP_N ? g->k : g->m, g->lda, batch, st); }
static long long extent_B(const gemm_t *g, int batch, long long st) { return extent(g->tb == CUBLAS_OP_N ? g->k : g->n, g->tb == CUBLAS_OP_N ? g->n : g->k, g->ldb, batch, st); }
static long long extent_C(const gemm_t *g, int batch, long long st) { return extent(g->m, g->n, g->ldc, batch, st); }
// [p, p + elems*esz) inside one device allocation
static int in_device(const void *p, long long elems, int esz) {
  if (elems == 0) return 1;
  long long bytes;
  if (elems < 0 || !p || __builtin_mul_overflow(elems, (long long)esz, &bytes)) return 0;
  return icudart_ptr_kind(p, (size_t)bytes) == ICUDART_PTR_DEVICE;
}
// one matrix set (single or strided batch): the operands' extents
static cublasStatus_t check_memory(const gemm_t *g, const void *A, const void *B, const void *C, int batch) {
  int esz = dsize(g->in), osz = dsize(g->out);
  if (g->k && (!in_device(A, extent_A(g, batch, g->sA), esz) || !in_device(B, extent_B(g, batch, g->sB), esz))) return CUBLAS_STATUS_INVALID_VALUE;
  if (!in_device(C, extent_C(g, batch, g->sC), osz)) return CUBLAS_STATUS_INVALID_VALUE;
  return CUBLAS_STATUS_SUCCESS;
}
// alpha and beta are read on the host (CUBLAS_POINTER_MODE_HOST, the only mode here); a device pointer is refused
static cublasStatus_t check_scalars(const void *alpha, const void *beta) {
  if (icudart_ptr_kind(alpha, 2) != ICUDART_PTR_HOST || icudart_ptr_kind(beta, 2) != ICUDART_PTR_HOST)
    return blas_unsupported("alpha/beta in device memory (CUBLAS_POINTER_MODE_DEVICE)");
  return CUBLAS_STATUS_SUCCESS;
}
// M7's host guard: the scalar kernels in the committed cubins index an operand with int
static int scalar_fits(const gemm_t *g) {
  long long a = extent_A(g, 1, 0), b = extent_B(g, 1, 0), c = extent_C(g, 1, 0);
  return a >= 0 && b >= 0 && c >= 0 && a <= INT_MAX && b <= INT_MAX && c <= INT_MAX;
}

// ---------------------------------------------------------------------------------------------------------------------
// launches. Caller holds h->lock and has resolved the stream.

static cublasStatus_t launched(cudaError_t e) {
  if (e == cudaSuccess) return CUBLAS_STATUS_SUCCESS;
  return e == cudaErrorMemoryAllocation ? CUBLAS_STATUS_ALLOC_FAILED : CUBLAS_STATUS_EXECUTION_FAILED;
}
static cublasStatus_t blas_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, unsigned gx, unsigned gy, unsigned gz,
                                  unsigned bx, unsigned by, const void *p, size_t plen, const char *detail) {
  return launched(icudart_launch(s, k, name, (icudart_dim3){ gx, gy, gz }, (icudart_dim3){ bx, by, 1 }, 0, p, plen, detail));
}
// the tensor-core kernels for a strided batch: grid (m/64, n/64, batch), gridDim.z capped at 65535 per launch
static cublasStatus_t launch_gemm_tc(handle_t *h, icudart_stream_t *s, const gemm_t *g, float alpha, const void *A, const void *B,
                                     float beta, void *C) {
  int oa = g->ta == CUBLAS_OP_N ? 0 : 1, ob = g->tb == CUBLAS_OP_N ? 0 : 1, m = g->m, n = g->n, k = g->k, batch = g->batch;
  char detail[160];
  // the vectorised kernels need the contiguous extent and its leading dimension in multiples of 8 elements and 16-byte
  // aligned bases (per batch element too)
  int v2 = (g->in == 1 || g->in == 2) && tc2_enabled() && ((oa == 0 ? m : k) % 8 == 0) && (g->lda % 8 == 0) &&
           ((ob == 0 ? k : n) % 8 == 0) && (g->ldb % 8 == 0) && (((uintptr_t)A & 15) == 0) && (((uintptr_t)B & 15) == 0) &&
           (g->sA % 8 == 0) && (g->sB % 8 == 0);
  if (v2) {
    // 128x128 tiles only when they fill the card (about two blocks per SM), else 64x64 tiles
    long long blocks128 = ((m + 127LL) / 128) * ((n + 127LL) / 128) * batch;
    int small = blocks128 < 2LL * 170;
    int S = small && splitk_enabled() ? icublas_splitk_plan(m, n, k, batch) : 1;
    if (S > 1 && splitk_workspace(h, s)) S = 1;
    if (S > 1) {
      const char *kname = tc2k_names[g->in == 2][oa * 2 + ob];
      tinynv_kernel_t kk = kernel(kname);
      if (!kk) return CUBLAS_STATUS_NOT_INITIALIZED;
      struct __attribute__((packed)) { uint64_t A, B, C; int64_t sA, sB, sC; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t out, pad; uint64_t ws, cnt; int32_t S; } q2;
      memset(&q2, 0, sizeof q2);
      q2.A = (uint64_t)(uintptr_t)A; q2.B = (uint64_t)(uintptr_t)B; q2.C = (uint64_t)(uintptr_t)C; q2.sA = g->sA; q2.sB = g->sB; q2.sC = g->sC;
      q2.m = m; q2.n = n; q2.k = k; q2.lda = g->lda; q2.ldb = g->ldb; q2.ldc = g->ldc; q2.alpha = alpha; q2.beta = beta; q2.out = g->out;
      q2.ws = (uint64_t)(uintptr_t)h->ws; q2.cnt = (uint64_t)(uintptr_t)h->cnt; q2.S = S;
      // offsets read from the sm_120 cubin's EIATTR_KPARAM_INFO for tinyblas_gemm_bf16_tc2k_tn (macuda)
      _Static_assert(offsetof(__typeof__(q2), out) == 0x50 && offsetof(__typeof__(q2), ws) == 0x58 && offsetof(__typeof__(q2), cnt) == 0x60 &&
                     offsetof(__typeof__(q2), S) == 0x68 && sizeof(q2) == 0x6c, "tc2k param blob must match the cubin's KPARAM_INFO");
      unsigned gx = (unsigned)((m + 63) / 64), gy = (unsigned)((n + 63) / 64), gz = (unsigned)(batch * S);
      static _Atomic int said;
      if (!atomic_exchange(&said, 1))
        blas_log("split-K ON (the default; TINYCUBLAS_SPLITK=0 turns it off): first %s m=%d n=%d k=%d batch=%d S=%d grid=(%u,%u,%u)", kname, m, n, k, batch, S, gx, gy, gz);
      snprintf(detail, sizeof detail, "m=%d n=%d k=%d out=%d S=%d", m, n, k, g->out, S);
      cublasStatus_t st = blas_launch(s, kk, kname, gx, gy, gz, 128, 1, &q2, sizeof q2, detail);
      if (st) h->cnt_dirty = 1;   // L12: a failed split leaves its counters unknown
      return st;
    }
    const char *kname = tc2_names[g->in == 2][(small ? 4 : 0) + oa * 2 + ob];
    tinynv_kernel_t kern = kernel(kname);
    if (!kern) return CUBLAS_STATUS_NOT_INITIALIZED;
    const int tile = small ? 64 : 128, nthreads = small ? 128 : 256, osz = dsize(g->out);
    struct __attribute__((packed)) { uint64_t A, B, C; int64_t sA, sB, sC; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t out; } q;
    q.sA = g->sA; q.sB = g->sB; q.sC = g->sC; q.m = m; q.n = n; q.k = k; q.lda = g->lda; q.ldb = g->ldb; q.ldc = g->ldc;
    q.alpha = alpha; q.beta = beta; q.out = g->out;
    unsigned gx = (unsigned)((m + tile - 1) / tile), gy = (unsigned)((n + tile - 1) / tile);
    snprintf(detail, sizeof detail, "m=%d n=%d k=%d out=%d", m, n, k, g->out);
    for (int b0 = 0; b0 < batch; b0 += 65535) {
      int nb = batch - b0 < 65535 ? batch - b0 : 65535;
      q.A = (uint64_t)(uintptr_t)((const char *)A + (long long)b0 * g->sA * 2);
      q.B = (uint64_t)(uintptr_t)((const char *)B + (long long)b0 * g->sB * 2);
      q.C = (uint64_t)(uintptr_t)((char *)C + (long long)b0 * g->sC * osz);
      cublasStatus_t st = blas_launch(s, kern, kname, gx, gy, (unsigned)nb, (unsigned)nthreads, 1, &q, sizeof q, detail);
      if (st) return st;
    }
    return CUBLAS_STATUS_SUCCESS;
  }
  if (g->in == 2) return CUBLAS_STATUS_NOT_SUPPORTED;   // bf16 has only the vectorised kernels: the caller takes the scalar one
  const char *kname = g->in == 0 ? "tinyblas_gemm_f32_tc" : "tinyblas_gemm_f16_tc";
  tinynv_kernel_t kern = kernel(kname);
  if (!kern) return CUBLAS_STATUS_NOT_INITIALIZED;
  const int esz = dsize(g->in), osz = dsize(g->out);
  struct __attribute__((packed)) { uint64_t A, B, C; int64_t sA, sB, sC; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t opA, opB, out; } p;
  p.sA = g->sA; p.sB = g->sB; p.sC = g->sC; p.m = m; p.n = n; p.k = k; p.lda = g->lda; p.ldb = g->ldb; p.ldc = g->ldc;
  p.alpha = alpha; p.beta = beta; p.opA = oa; p.opB = ob; p.out = g->out;
  unsigned gx = (unsigned)((m + 63) / 64), gy = (unsigned)((n + 63) / 64);
  snprintf(detail, sizeof detail, "m=%d n=%d k=%d out=%d", m, n, k, g->out);
  for (int b0 = 0; b0 < batch; b0 += 65535) {
    int nb = batch - b0 < 65535 ? batch - b0 : 65535;
    p.A = (uint64_t)(uintptr_t)((const char *)A + (long long)b0 * g->sA * esz);
    p.B = (uint64_t)(uintptr_t)((const char *)B + (long long)b0 * g->sB * esz);
    p.C = (uint64_t)(uintptr_t)((char *)C + (long long)b0 * g->sC * osz);
    cublasStatus_t st = blas_launch(s, kern, kname, gx, gy, (unsigned)nb, 128, 1, &p, sizeof p, detail);
    if (st) return st;
  }
  return CUBLAS_STATUS_SUCCESS;
}
// TF32 (M6): only when the compute type or the handle's math mode asks for it
static int tf32_allowed(const handle_t *h, cublasComputeType_t ct) {
  if (ct == CUBLAS_COMPUTE_32F_FAST_TF32 || ct == CUBLAS_COMPUTE_32F_FAST_16F || ct == CUBLAS_COMPUTE_32F_FAST_16BF) return 1;
  unsigned base = (unsigned)h->math & ~(unsigned)CUBLAS_MATH_DISALLOW_REDUCED_PRECISION_REDUCTION;
  return ct == CUBLAS_COMPUTE_32F && base == CUBLAS_TF32_TENSOR_OP_MATH;
}
static cublasStatus_t launch_scalar(icudart_stream_t *s, const gemm_t *g, float alpha, const void *A, const void *B, float beta, void *C) {
  if (!scalar_fits(g)) return blas_unsupported("a scalar-kernel GEMM with an operand past INT_MAX elements (cubins not yet rebuilt with the M7 fix)");
  tinynv_kernel_t kern = kernel("tinyblas_gemm_f32");
  if (!kern) return CUBLAS_STATUS_NOT_INITIALIZED;
  struct __attribute__((packed)) { uint64_t A, B, C; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t opA, opB, in, out; } p;
  p.A = (uint64_t)(uintptr_t)A; p.B = (uint64_t)(uintptr_t)B; p.C = (uint64_t)(uintptr_t)C; p.m = g->m; p.n = g->n; p.k = g->k;
  p.lda = g->lda; p.ldb = g->ldb; p.ldc = g->ldc; p.alpha = alpha; p.beta = beta;
  p.opA = g->ta == CUBLAS_OP_N ? 0 : 1; p.opB = g->tb == CUBLAS_OP_N ? 0 : 1; p.in = g->in; p.out = g->out;
  unsigned gx = (unsigned)((g->m + 15) / 16), gy = (unsigned)((g->n + 15) / 16);
  char detail[96];
  snprintf(detail, sizeof detail, "m=%d n=%d k=%d in=%d out=%d", g->m, g->n, g->k, g->in, g->out);
  return blas_launch(s, kern, "tinyblas_gemm_f32", gx, gy, 1, 16, 16, &p, sizeof p, detail);
}
// One GEMM or one strided batch whose arguments and memory are checked.
static cublasStatus_t run_gemm(handle_t *h, icudart_stream_t *s, gemm_t *g, cublasComputeType_t ct, float alpha, const void *A,
                               const void *B, float beta, void *C) {
  int tc = g->k > 0 && tc_enabled() && (g->in == 1 || g->in == 2 || (g->in == 0 && tf32_allowed(h, ct)));
  if (tc) {
    cublasStatus_t st = launch_gemm_tc(h, s, g, alpha, A, B, beta, C);
    if (st != CUBLAS_STATUS_NOT_SUPPORTED) return st;
  }
  // the scalar kernel, one launch per batch element
  int esz = dsize(g->in), osz = dsize(g->out), batch = g->batch;
  for (int i = 0; i < batch; i++) {
    // with k 0, A and B are not read and may be NULL (cuBLAS allows it): no element offset is formed from them
    const char *Ai = A ? (const char *)A + (long long)i * g->sA * esz : NULL, *Bi = B ? (const char *)B + (long long)i * g->sB * esz : NULL;
    cublasStatus_t st = launch_scalar(s, g, alpha, Ai, Bi, beta, (char *)C + (long long)i * g->sC * osz);
    if (st) return st;
  }
  return CUBLAS_STATUS_SUCCESS;
}
// Every single and strided GEMM: contract, types, memory, then launch, under the handle's lock.
static cublasStatus_t gemm_entry(cublasHandle_t p, gemm_t *g, cudaDataType At, cudaDataType Bt, cudaDataType Ct, cublasComputeType_t ct,
                                 const void *alpha, const void *A, const void *B, const void *beta, void *C) {
  handle_t *h = H(p);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  cublasStatus_t st = check_args(g, alpha, beta);
  if (st) return st;
  if (type_contract(At, Bt, Ct, ct, &g->in, &g->out)) return types_refused();
  if (!g->m || !g->n || !g->batch) return CUBLAS_STATUS_SUCCESS;
  if ((st = check_memory(g, A, B, C, g->batch)) || (st = check_scalars(alpha, beta))) return st;
  float al = scalar_of(alpha, ct), be = scalar_of(beta, ct);
  pthread_mutex_lock(&h->lock);
  icudart_stream_t *s;
  if (icudart_enter() || icudart_stream(h->stream, &s)) st = CUBLAS_STATUS_EXECUTION_FAILED;
  else st = run_gemm(h, s, g, ct, al, A, B, be, C);
  pthread_mutex_unlock(&h->lock);
  return st;
}

cublasStatus_t cublasSgemm_v2(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k, const float *alpha,
                              const float *A, int lda, const float *B, int ldb, const float *beta, float *C, int ldc) {
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, 1, 0, 0, 0, 0, 0 };
  return gemm_entry(h, &g, CUDA_R_32F, CUDA_R_32F, CUDA_R_32F, CUBLAS_COMPUTE_32F, alpha, A, B, beta, C);
}
cublasStatus_t cublasGemmEx(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k, const void *alpha,
                            const void *A, cudaDataType At, int lda, const void *B, cudaDataType Bt, int ldb, const void *beta, void *C,
                            cudaDataType Ct, int ldc, cublasComputeType_t ct, cublasGemmAlgo_t algo) {
  (void)algo;
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, 1, 0, 0, 0, 0, 0 };
  return gemm_entry(h, &g, At, Bt, Ct, ct, alpha, A, B, beta, C);
}
cublasStatus_t cublasGemmStridedBatchedEx(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k,
                                          const void *alpha, const void *A, cudaDataType At, int lda, long long sA, const void *B,
                                          cudaDataType Bt, int ldb, long long sB, const void *beta, void *C, cudaDataType Ct, int ldc,
                                          long long sC, int batch, cublasComputeType_t ct, cublasGemmAlgo_t algo) {
  (void)algo;
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, batch, sA, sB, sC, 0, 0 };
  return gemm_entry(h, &g, At, Bt, Ct, ct, alpha, A, B, beta, C);
}
cublasStatus_t cublasSgemmStridedBatched(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k,
                                         const float *alpha, const float *A, int lda, long long sA, const float *B, int ldb, long long sB,
                                         const float *beta, float *C, int ldc, long long sC, int batch) {
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, batch, sA, sB, sC, 0, 0 };
  return gemm_entry(h, &g, CUDA_R_32F, CUDA_R_32F, CUDA_R_32F, CUBLAS_COMPUTE_32F, alpha, A, B, beta, C);
}

// ---------------------------------------------------------------------------------------------------------------------
// pointer-array batches. The arrays of matrix pointers live in device memory. Eagerly the host reads them back and checks
// and launches each element. Under a capture the kernel that fills them has only been recorded, so the call becomes one
// node per 65535 elements of a *_ptrs kernel that reads element blockIdx.z of the arrays on the device (macuda,
// 2026-11-19); the arrays are checked, their contents cannot be.

static cublasStatus_t batched_captured(icudart_stream_t *s, const gemm_t *g, float alpha, const void *const *Ad, const void *const *Bd,
                                       float beta, void *const *Cd, cublasComputeType_t ct, const handle_t *h) {
  int tc = (g->in == 1 || (g->in == 0 && tf32_allowed(h, ct))) && tc_enabled();
  if (!tc && !scalar_fits(g)) return blas_unsupported("a scalar-kernel GEMM with an operand past INT_MAX elements (cubins not yet rebuilt with the M7 fix)");
  const char *kname = !tc ? "tinyblas_gemm_f32_ptrs" : g->in == 0 ? "tinyblas_gemm_f32_tc_ptrs" : "tinyblas_gemm_f16_tc_ptrs";
  tinynv_kernel_t kern = kernel(kname);
  if (!kern) return CUBLAS_STATUS_NOT_INITIALIZED;
  static _Atomic int said;
  if (!atomic_exchange(&said, 1)) blas_log("pointer-array batched GEMM under a stream capture: recorded as %s, the pointers read on the device at each replay", kname);
  struct __attribute__((packed)) { uint64_t A, B, C; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t opA, opB, out; } q;
  struct __attribute__((packed)) { uint64_t A, B, C; int32_t m, n, k, lda, ldb, ldc; float alpha, beta; int32_t opA, opB, in, out; } p;
  _Static_assert(sizeof(q) == 0x44 && sizeof(p) == 0x48, "*_ptrs param blobs must match the cubin's KPARAM_INFO");
  q.m = p.m = g->m; q.n = p.n = g->n; q.k = p.k = g->k; q.lda = p.lda = g->lda; q.ldb = p.ldb = g->ldb; q.ldc = p.ldc = g->ldc;
  q.alpha = p.alpha = alpha; q.beta = p.beta = beta; q.opA = p.opA = g->ta == CUBLAS_OP_N ? 0 : 1; q.opB = p.opB = g->tb == CUBLAS_OP_N ? 0 : 1;
  q.out = p.out = g->out; p.in = g->in;
  unsigned t = tc ? 64 : 16, gx = (unsigned)((g->m + t - 1) / t), gy = (unsigned)((g->n + t - 1) / t), bx = tc ? 128 : 16, by = tc ? 1 : 16;
  for (int b0 = 0; b0 < g->batch; b0 += 65535) {
    int nb = g->batch - b0 < 65535 ? g->batch - b0 : 65535;
    q.A = p.A = (uint64_t)(uintptr_t)(Ad + b0); q.B = p.B = (uint64_t)(uintptr_t)(Bd + b0); q.C = p.C = (uint64_t)(uintptr_t)(Cd + b0);
    char detail[200];
    snprintf(detail, sizeof detail, "m=%d n=%d k=%d in=%d out=%d Aarray=%#llx Barray=%#llx Carray=%#llx", g->m, g->n, g->k, g->in, g->out,
             (unsigned long long)q.A, (unsigned long long)q.B, (unsigned long long)q.C);
    cublasStatus_t st = blas_launch(s, kern, kname, gx, gy, (unsigned)nb, bx, by, tc ? (const void *)&q : (const void *)&p, tc ? sizeof q : sizeof p, detail);
    if (st) return st;
  }
  return CUBLAS_STATUS_SUCCESS;
}
// the batch's pointer arrays, read back to the host (NULL on failure, *st set)
static void **read_ptrs(icudart_stream_t *s, const void *dev, int batch, cublasStatus_t *st) {
  void **v = malloc(sizeof(void *) * (size_t)batch);
  if (!v) { *st = CUBLAS_STATUS_ALLOC_FAILED; return NULL; }
  if (icudart_memcpy(s, v, dev, sizeof(void *) * (size_t)batch, cudaMemcpyDeviceToHost, 1)) { free(v); *st = CUBLAS_STATUS_EXECUTION_FAILED; return NULL; }
  return v;
}
static cublasStatus_t batched(cublasHandle_t ph, gemm_t *g, cudaDataType At, cudaDataType Bt, cudaDataType Ct, cublasComputeType_t ct,
                              const void *alpha, const void *const *Ad, const void *const *Bd, const void *beta, void *const *Cd) {
  handle_t *h = H(ph);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  cublasStatus_t st = check_args(g, alpha, beta);
  if (st) return st;
  if (type_contract(At, Bt, Ct, ct, &g->in, &g->out)) return types_refused();
  if (!g->m || !g->n || !g->batch) return CUBLAS_STATUS_SUCCESS;
  size_t arr = sizeof(void *) * (size_t)g->batch;
  if (icudart_ptr_kind(Ad, arr) != ICUDART_PTR_DEVICE || icudart_ptr_kind(Bd, arr) != ICUDART_PTR_DEVICE || icudart_ptr_kind(Cd, arr) != ICUDART_PTR_DEVICE)
    return CUBLAS_STATUS_INVALID_VALUE;
  if ((st = check_scalars(alpha, beta))) return st;
  float al = scalar_of(alpha, ct), be = scalar_of(beta, ct);
  pthread_mutex_lock(&h->lock);
  icudart_stream_t *s;
  if (icudart_enter() || icudart_stream(h->stream, &s)) { pthread_mutex_unlock(&h->lock); return CUBLAS_STATUS_EXECUTION_FAILED; }
  if (icudart_capturing(s)) {
    st = batched_captured(s, g, al, Ad, Bd, be, Cd, ct, h);
    pthread_mutex_unlock(&h->lock);
    return st;
  }
  void **A = read_ptrs(s, Ad, g->batch, &st), **B = A ? read_ptrs(s, Bd, g->batch, &st) : NULL, **C = B ? read_ptrs(s, Cd, g->batch, &st) : NULL;
  if (C) {
    gemm_t one = *g;
    one.batch = 1;
    for (int i = 0; i < g->batch && !st; i++) {
      if ((st = check_memory(&one, A[i], B[i], C[i], 1))) break;
      st = run_gemm(h, s, &one, ct, al, A[i], B[i], be, C[i]);
    }
  }
  pthread_mutex_unlock(&h->lock);
  free(A); free(B); free(C);
  return st;
}
cublasStatus_t cublasSgemmBatched(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k, const float *alpha,
                                  const float *const A[], int lda, const float *const B[], int ldb, const float *beta, float *const C[],
                                  int ldc, int batch) {
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, batch, 0, 0, 0, 0, 0 };
  return batched(h, &g, CUDA_R_32F, CUDA_R_32F, CUDA_R_32F, CUBLAS_COMPUTE_32F, alpha, (const void *const *)A, (const void *const *)B, beta,
                 (void *const *)C);
}
cublasStatus_t cublasGemmBatchedEx(cublasHandle_t h, cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k, const void *alpha,
                                   const void *const A[], cudaDataType At, int lda, const void *const B[], cudaDataType Bt, int ldb,
                                   const void *beta, void *const C[], cudaDataType Ct, int ldc, int batch, cublasComputeType_t ct,
                                   cublasGemmAlgo_t algo) {
  (void)algo;
  gemm_t g = { ta, tb, m, n, k, lda, ldb, ldc, batch, 0, 0, 0, 0, 0 };
  return batched(h, &g, At, Bt, Ct, ct, alpha, A, B, beta, C);
}
// X * A = alpha * B with A upper-triangular, in place in B: the one case ggml issues (solve_tri.cu); others NOT_SUPPORTED
cublasStatus_t cublasStrsmBatched(cublasHandle_t ph, cublasSideMode_t side, cublasFillMode_t uplo, cublasOperation_t trans,
                                  cublasDiagType_t diag, int m, int n, const float *alpha, const float *const A[], int lda,
                                  float *const B[], int ldb, int batch) {
  handle_t *h = H(ph);
  if (!h) return CUBLAS_STATUS_NOT_INITIALIZED;
  if (m < 0 || n < 0 || batch < 0 || !alpha || lda < max1(side == CUBLAS_SIDE_LEFT ? m : n) || ldb < max1(m)) return CUBLAS_STATUS_INVALID_VALUE;
  if (side != CUBLAS_SIDE_RIGHT || uplo != CUBLAS_FILL_MODE_UPPER || trans != CUBLAS_OP_N || diag != CUBLAS_DIAG_NON_UNIT)
    return blas_unsupported("cublasStrsmBatched (other than side right, upper, no transpose, non-unit)");
  if (!m || !n || !batch) return CUBLAS_STATUS_SUCCESS;
  size_t arr = sizeof(void *) * (size_t)batch;
  if (icudart_ptr_kind(A, arr) != ICUDART_PTR_DEVICE || icudart_ptr_kind(B, arr) != ICUDART_PTR_DEVICE) return CUBLAS_STATUS_INVALID_VALUE;
  if (icudart_ptr_kind(alpha, 4) != ICUDART_PTR_HOST) return blas_unsupported("alpha/beta in device memory (CUBLAS_POINTER_MODE_DEVICE)");
  float al;
  memcpy(&al, alpha, 4);
  long long ea = extent(n, n, lda, 1, 0), eb = extent(m, n, ldb, 1, 0);
  if (ea > INT_MAX || eb > INT_MAX) return blas_unsupported("cublasStrsmBatched with an operand past INT_MAX elements");
  cublasStatus_t st = CUBLAS_STATUS_SUCCESS;
  pthread_mutex_lock(&h->lock);
  icudart_stream_t *s;
  tinynv_kernel_t kern = NULL;
  if (icudart_enter() || icudart_stream(h->stream, &s)) st = CUBLAS_STATUS_EXECUTION_FAILED;
  else if (icudart_capturing(s)) {
    if (!(kern = kernel("tinyblas_trsm_rupn_f32_ptrs"))) st = CUBLAS_STATUS_NOT_INITIALIZED;
    struct __attribute__((packed)) { uint64_t A, X; int32_t k, n, lda, ldb; float alpha; } p = { 0, 0, m, n, lda, ldb, al };
    _Static_assert(sizeof(p) == 0x24, "trsm *_ptrs param blob must match the cubin's KPARAM_INFO");
    unsigned gx = (unsigned)((m + 255) / 256);
    for (int b0 = 0; b0 < batch && !st; b0 += 65535) {
      int nb = batch - b0 < 65535 ? batch - b0 : 65535;
      p.A = (uint64_t)(uintptr_t)(A + b0); p.X = (uint64_t)(uintptr_t)(B + b0);
      char detail[160];
      snprintf(detail, sizeof detail, "k=%d n=%d Aarray=%#llx Xarray=%#llx", m, n, (unsigned long long)p.A, (unsigned long long)p.X);
      st = blas_launch(s, kern, "tinyblas_trsm_rupn_f32_ptrs", gx, 1, (unsigned)nb, 256, 1, &p, sizeof p, detail);
    }
  } else if (!(kern = kernel("tinyblas_trsm_rupn_f32"))) st = CUBLAS_STATUS_NOT_INITIALIZED;
  else {
    void **Ah = read_ptrs(s, A, batch, &st), **Bh = Ah ? read_ptrs(s, B, batch, &st) : NULL;
    for (int i = 0; Bh && i < batch && !st; i++) {
      if (!in_device(Ah[i], ea, 4) || !in_device(Bh[i], eb, 4)) { st = CUBLAS_STATUS_INVALID_VALUE; break; }
      struct __attribute__((packed)) { uint64_t A, X; int32_t k, n, lda, ldb; float alpha; } p = { (uint64_t)(uintptr_t)Ah[i], (uint64_t)(uintptr_t)Bh[i], m, n, lda, ldb, al };
      char detail[96];
      snprintf(detail, sizeof detail, "k=%d n=%d batch %d/%d", m, n, i + 1, batch);
      st = blas_launch(s, kern, "tinyblas_trsm_rupn_f32", (unsigned)((m + 255) / 256), 1, 1, 256, 1, &p, sizeof p, detail);
    }
    free(Ah); free(Bh);
  }
  pthread_mutex_unlock(&h->lock);
  return st;
}

const char *cublasGetStatusString(cublasStatus_t s) {
  switch (s) {
    case CUBLAS_STATUS_SUCCESS: return "CUBLAS_STATUS_SUCCESS";
    case CUBLAS_STATUS_NOT_INITIALIZED: return "CUBLAS_STATUS_NOT_INITIALIZED";
    case CUBLAS_STATUS_ALLOC_FAILED: return "CUBLAS_STATUS_ALLOC_FAILED";
    case CUBLAS_STATUS_INVALID_VALUE: return "CUBLAS_STATUS_INVALID_VALUE";
    case CUBLAS_STATUS_ARCH_MISMATCH: return "CUBLAS_STATUS_ARCH_MISMATCH";
    case CUBLAS_STATUS_MAPPING_ERROR: return "CUBLAS_STATUS_MAPPING_ERROR";
    case CUBLAS_STATUS_EXECUTION_FAILED: return "CUBLAS_STATUS_EXECUTION_FAILED";
    case CUBLAS_STATUS_INTERNAL_ERROR: return "CUBLAS_STATUS_INTERNAL_ERROR";
    case CUBLAS_STATUS_NOT_SUPPORTED: return "CUBLAS_STATUS_NOT_SUPPORTED";
    case CUBLAS_STATUS_LICENSE_ERROR: return "CUBLAS_STATUS_LICENSE_ERROR";
    default: return "CUBLAS_STATUS_UNKNOWN_ERROR";
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// cuBLASLt: ggml-cuda's FP8 path (fp8.cu) links these unconditionally and reaches them only for an F8_E4M3 weight on an
// Ada or newer card. Create/set/destroy are wrapped in CUBLAS_CHECK there, so they are real (descriptors are allocations
// of the header's opaque sizes); the heuristic offers no algorithm (NOT_SUPPORTED, returnAlgoCount 0), on which fp8.cu
// falls back to the non-FP8 path; cublasLtMatmul is then unreachable from ggml and refuses.
struct cublasLtContext { int unused; };
cublasStatus_t cublasLtCreate(cublasLtHandle_t *h) {
  if (!h) return CUBLAS_STATUS_INVALID_VALUE;
  *h = calloc(1, sizeof(struct cublasLtContext));
  return *h ? CUBLAS_STATUS_SUCCESS : CUBLAS_STATUS_ALLOC_FAILED;
}
cublasStatus_t cublasLtDestroy(cublasLtHandle_t h) { free(h); return CUBLAS_STATUS_SUCCESS; }
#define LT_CREATE(T, out) do { if (!(out)) return CUBLAS_STATUS_INVALID_VALUE; *(out) = calloc(1, sizeof(T)); return *(out) ? CUBLAS_STATUS_SUCCESS : CUBLAS_STATUS_ALLOC_FAILED; } while (0)
cublasStatus_t cublasLtMatmulDescCreate(cublasLtMatmulDesc_t *d, cublasComputeType_t ct, cudaDataType_t st) {
  (void)ct; (void)st;
  LT_CREATE(cublasLtMatmulDescOpaque_t, d);
}
cublasStatus_t cublasLtMatmulDescDestroy(cublasLtMatmulDesc_t d) { free(d); return CUBLAS_STATUS_SUCCESS; }
// Attribute sets are validated - an attribute this header defines, with the size of its documented type (cuBLASLt docs,
// cublasLtMatmulDescAttributes_t / cublasLtMatrixLayoutAttribute_t) - and not stored: no cuBLASLt kernel reads them.
// Anything else is INVALID_VALUE, as cuBLASLt returns it.
static size_t lt_desc_attr_size(int a) {
  switch (a) {
    case CUBLASLT_MATMUL_DESC_COMPUTE_TYPE: case CUBLASLT_MATMUL_DESC_SCALE_TYPE: case CUBLASLT_MATMUL_DESC_POINTER_MODE:
    case CUBLASLT_MATMUL_DESC_TRANSA: case CUBLASLT_MATMUL_DESC_TRANSB: case CUBLASLT_MATMUL_DESC_TRANSC:
    case CUBLASLT_MATMUL_DESC_FILL_MODE: case CUBLASLT_MATMUL_DESC_EPILOGUE: case CUBLASLT_MATMUL_DESC_SM_COUNT_TARGET:
    case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_DATA_TYPE: case CUBLASLT_MATMUL_DESC_BIAS_DATA_TYPE:
    case CUBLASLT_MATMUL_DESC_A_SCALE_MODE: case CUBLASLT_MATMUL_DESC_B_SCALE_MODE: case CUBLASLT_MATMUL_DESC_C_SCALE_MODE:
    case CUBLASLT_MATMUL_DESC_D_SCALE_MODE: case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_SCALE_MODE: case CUBLASLT_MATMUL_DESC_D_OUT_SCALE_MODE:
      return 4;
    case CUBLASLT_MATMUL_DESC_FAST_ACCUM:
      return 1;
    case CUBLASLT_MATMUL_DESC_BIAS_POINTER: case CUBLASLT_MATMUL_DESC_BIAS_BATCH_STRIDE: case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_POINTER:
    case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_LD: case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_BATCH_STRIDE:
    case CUBLASLT_MATMUL_DESC_ALPHA_VECTOR_BATCH_STRIDE: case CUBLASLT_MATMUL_DESC_A_SCALE_POINTER: case CUBLASLT_MATMUL_DESC_B_SCALE_POINTER:
    case CUBLASLT_MATMUL_DESC_C_SCALE_POINTER: case CUBLASLT_MATMUL_DESC_D_SCALE_POINTER: case CUBLASLT_MATMUL_DESC_AMAX_D_POINTER:
    case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_SCALE_POINTER: case CUBLASLT_MATMUL_DESC_EPILOGUE_AUX_AMAX_POINTER:
    case CUBLASLT_MATMUL_DESC_D_OUT_SCALE_POINTER: case CUBLASLT_MATMUL_DESC_EMULATION_DESCRIPTOR:
      return 8;
    default: return 0;
  }
}
static size_t lt_layout_attr_size(int a) {
  switch (a) {
    case CUBLASLT_MATRIX_LAYOUT_TYPE: case CUBLASLT_MATRIX_LAYOUT_ORDER: case CUBLASLT_MATRIX_LAYOUT_BATCH_COUNT:
    case CUBLASLT_MATRIX_LAYOUT_BATCH_MODE:
      return 4;
    case CUBLASLT_MATRIX_LAYOUT_ROWS: case CUBLASLT_MATRIX_LAYOUT_COLS: case CUBLASLT_MATRIX_LAYOUT_LD:
    case CUBLASLT_MATRIX_LAYOUT_STRIDED_BATCH_OFFSET: case CUBLASLT_MATRIX_LAYOUT_PLANE_OFFSET:
      return 8;
    default: return 0;
  }
}
cublasStatus_t cublasLtMatmulDescSetAttribute(cublasLtMatmulDesc_t d, cublasLtMatmulDescAttributes_t a, const void *buf, size_t n) {
  size_t want = lt_desc_attr_size((int)a);
  return d && buf && want && n == want ? CUBLAS_STATUS_SUCCESS : CUBLAS_STATUS_INVALID_VALUE;
}
cublasStatus_t cublasLtMatrixLayoutCreate(cublasLtMatrixLayout_t *l, cudaDataType t, uint64_t rows, uint64_t cols, int64_t ld) {
  (void)t; (void)rows; (void)cols; (void)ld;
  LT_CREATE(cublasLtMatrixLayoutOpaque_t, l);
}
cublasStatus_t cublasLtMatrixLayoutDestroy(cublasLtMatrixLayout_t l) { free(l); return CUBLAS_STATUS_SUCCESS; }
cublasStatus_t cublasLtMatrixLayoutSetAttribute(cublasLtMatrixLayout_t l, cublasLtMatrixLayoutAttribute_t a, const void *buf, size_t n) {
  size_t want = lt_layout_attr_size((int)a);
  return l && buf && want && n == want ? CUBLAS_STATUS_SUCCESS : CUBLAS_STATUS_INVALID_VALUE;
}
cublasStatus_t cublasLtMatmulPreferenceCreate(cublasLtMatmulPreference_t *p) { LT_CREATE(cublasLtMatmulPreferenceOpaque_t, p); }
cublasStatus_t cublasLtMatmulPreferenceDestroy(cublasLtMatmulPreference_t p) { free(p); return CUBLAS_STATUS_SUCCESS; }
#undef LT_CREATE
cublasStatus_t cublasLtMatmulAlgoGetHeuristic(cublasLtHandle_t h, cublasLtMatmulDesc_t op, cublasLtMatrixLayout_t a, cublasLtMatrixLayout_t b,
                                              cublasLtMatrixLayout_t c, cublasLtMatrixLayout_t d, cublasLtMatmulPreference_t pref,
                                              int requested, cublasLtMatmulHeuristicResult_t results[], int *returned) {
  (void)h; (void)op; (void)a; (void)b; (void)c; (void)d; (void)pref; (void)results;
  if (!returned || requested <= 0) return CUBLAS_STATUS_INVALID_VALUE;
  *returned = 0;
  return blas_unsupported("cublasLtMatmulAlgoGetHeuristic (no cuBLASLt kernels: no algorithm is offered)");
}
cublasStatus_t cublasLtMatmul(cublasLtHandle_t h, cublasLtMatmulDesc_t op, const void *alpha, const void *A, cublasLtMatrixLayout_t ad,
                              const void *B, cublasLtMatrixLayout_t bd, const void *beta, const void *C, cublasLtMatrixLayout_t cd,
                              void *D, cublasLtMatrixLayout_t dd, const cublasLtMatmulAlgo_t *algo, void *ws, size_t wsn, cudaStream_t s) {
  (void)h; (void)op; (void)alpha; (void)A; (void)ad; (void)B; (void)bd; (void)beta; (void)C; (void)cd; (void)D; (void)dd; (void)algo;
  (void)ws; (void)wsn; (void)s;
  return blas_unsupported("cublasLtMatmul (no cuBLASLt kernels)");
}
