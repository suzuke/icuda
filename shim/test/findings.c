// shim/test/findings.c - one API case (at least) per audit E/F finding the shim fixes, on the recording driver
// (mock_tinynv.c). Only the public CUDA / cuBLAS API and the mock's record are used, so the same file builds against
// macuda's shim (`make test-shim-red`, -DSHIM_OLD) and against this one (`make test-shim`).
// New file (no macuda origin). Each case is marked RED (fails on macuda @ 4dfe821: the finding is real and this case
// sees it) or GREEN (passes there too: a guard that the rewrite did not break what worked).
// Usage: findings [--old] [case ...]
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cuda_runtime_api.h>
#include <cublas_v2.h>
#include <cublasLt.h>
#include "mock_tinynv.h"
#include "harness.h"
#include "fixture.h"

// the ABI clang's host stubs call (not declared by the CUDA 13 headers; shim/include/icudart_compat.h for C++)
void **__cudaRegisterFatBinary(void *fat);
void __cudaRegisterFatBinaryEnd(void **h);
void __cudaUnregisterFatBinary(void **h);
void __cudaRegisterFunction(void **h, const char *hostFun, char *devFun, const char *name, int tl, void *a, void *b, void *c, void *d, int *e);
void __cudaRegisterVar(void **h, char *hv, char *dv, const char *n, int ext, size_t s, int c, int g);
cudaError_t cudaConfigureCall(dim3 grid, dim3 block, size_t sh, cudaStream_t s);
cudaError_t cudaSetupArgument(const void *arg, size_t size, size_t offset);
cudaError_t cudaLaunch(const void *func);

// ---------------------------------------------------------------------------------------------------------------------
// fixtures

// host stubs: their addresses are the kernels' identities
static char k_ok, k_refuse, k_driverfail, k_missing, k_two;
static void **g_mod;
static void register_kernels(void) {
  make_fatbin();
  g_mod = __cudaRegisterFatBinary(&g_wrap);
  __cudaRegisterFunction(g_mod, &k_ok, (char *)"k_ok", "k_ok", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFunction(g_mod, &k_refuse, (char *)"k_refuse", "k_refuse", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFunction(g_mod, &k_driverfail, (char *)"k_driverfail", "k_driverfail", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFunction(g_mod, &k_missing, (char *)"k_missing", "k_missing", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFunction(g_mod, &k_two, (char *)"k_two", "k_two", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFatBinaryEnd(g_mod);
}
static dim3 D3(unsigned x, unsigned y, unsigned z) { dim3 d; d.x = x; d.y = y; d.z = z; return d; }
// a classic-ABI launch of fn with one 8-byte argument
static cudaError_t classic(const void *fn, unsigned gx, cudaStream_t s, uint64_t arg) {
  cudaError_t e = cudaConfigureCall(D3(gx, 1, 1), D3(32, 1, 1), 0, s);
  if (e) return e;
  if ((e = cudaSetupArgument(&arg, 8, 0))) { (void)cudaLaunch(fn); return e; }
  return cudaLaunch(fn);
}
static int last_launch(mock_rec_t *out) {
  for (int i = mock_nrec(); i-- > 0;) { mock_rec_t r = mock_rec(i); if (r.kind == MOCK_LAUNCH) { *out = r; return 1; } }
  return 0;
}
static void *dmalloc(size_t n) { void *p = NULL; return cudaMalloc(&p, n) == cudaSuccess ? p : NULL; }
static const float one = 1.f, zero = 0.f;

// ---------------------------------------------------------------------------------------------------------------------
// H1: the last error, per thread, with CUDA's sticky errors

static int h1_success_keeps_error(void) {
  char buf[16];   // a refusal macuda's shim also makes, so the case is red only for H1
  CHECK(cudaHostRegister(buf, sizeof buf, 0) == cudaErrorNotSupported, "cudaHostRegister is refused");
  char *d = dmalloc(64);   // the audit's probe: a refusal, then a successful cudaMemsetAsync
  CHECK(d && cudaMemsetAsync(d, 0, 64, 0) == cudaSuccess, "a later call succeeds");
  cudaError_t e = cudaGetLastError();
  CHECK(e == cudaErrorNotSupported, "cudaGetLastError still reports the refusal after a success (got %d)", e);
  CHECK(cudaGetLastError() == cudaSuccess, "and reading it cleared it");
  return 0;
}
static cudaError_t g_thread_err;
static void *h1_other(void *a) { (void)a; g_thread_err = cudaGetLastError(); return NULL; }
static int h1_per_thread(void) {
  char buf[16];
  CHECK(cudaHostRegister(buf, sizeof buf, 0) == cudaErrorNotSupported, "a refusal on this thread");
  pthread_t t;
  pthread_create(&t, NULL, h1_other, NULL);
  pthread_join(t, NULL);
  CHECK(g_thread_err == cudaSuccess, "another thread does not see this thread's error (got %d)", g_thread_err);
  CHECK(cudaPeekAtLastError() == cudaErrorNotSupported, "this thread still does");
  return 0;
}
static int h1_refused_launch_surfaces(void) {
  register_kernels();
  cudaError_t e = classic(&k_refuse, 1, 0, 0);
  CHECK(e != cudaSuccess, "a launch the driver refused is an error (got %d)", e);
  CHECK(cudaDeviceSynchronize() == cudaSuccess, "a synchronise afterwards succeeds");
  CHECK(cudaGetLastError() == e && e != cudaSuccess, "and cudaGetLastError still reports the refused launch");
  return 0;
}
// The driver's lost latch (tinynv_device_lost, the shim's request to libicuda): any failure while the device is lost
// is the sticky launch failure, whichever call it came from - not only a launch's. macuda's shim had no such query: a
// cudaMalloc refused after the session died was "out of memory", and the next call tried again.
static int drv_lost_sticky(void) {
  void *p = dmalloc(64), *q = NULL;
  CHECK(p != NULL, "a cudaMalloc on a healthy device");
  CHECK(cudaMalloc(&q, (size_t)13 << 30) == cudaErrorMemoryAllocation, "too much memory, while not lost, is out of memory");
  CHECK(cudaGetLastError() == cudaErrorMemoryAllocation && cudaGetLastError() == cudaSuccess, "and not sticky");
  mock_set_lost(1);   // TINYNV_LOST_TRANSPORT (not in macuda's tinynv.h, which test-shim-red builds against)
  CHECK(cudaMalloc(&q, (size_t)13 << 30) == cudaErrorLaunchFailure, "the same refusal on a lost device is the launch failure");
  CHECK(cudaGetLastError() == cudaErrorLaunchFailure && cudaGetLastError() == cudaErrorLaunchFailure, "sticky");
  CHECK(cudaMalloc(&q, 64) == cudaErrorLaunchFailure && cudaFree(p) == cudaErrorLaunchFailure, "every later call returns it");
  return 0;
}
static int h1_sticky(void) {
  register_kernels();
  cudaError_t e = classic(&k_driverfail, 1, 0, 0);
  CHECK(e == cudaErrorLaunchFailure, "a dead queue under a launch is cudaErrorLaunchFailure (got %d)", e);
  CHECK(cudaGetLastError() == cudaErrorLaunchFailure && cudaGetLastError() == cudaErrorLaunchFailure, "sticky: cudaGetLastError does not clear it");
  void *p = NULL;
  CHECK(cudaMalloc(&p, 64) == cudaErrorLaunchFailure, "every later call returns it");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// H2: stream handles (cuBLAS and the runtime)

static int gemm16(cublasHandle_t h) {
  float *A = dmalloc(16 * 16 * 4), *B = dmalloc(16 * 16 * 4), *C = dmalloc(16 * 16 * 4);
  return cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 16, B, 16, &zero, C, 16);
}
static int h2_cublas_stream_zero(void) {
  cublasHandle_t h;
  CHECK(cublasCreate(&h) == CUBLAS_STATUS_SUCCESS, "cublasCreate");
  CHECK(cublasSetStream(h, 0) == CUBLAS_STATUS_SUCCESS, "SetStream(0)");
  CHECK(gemm16(h) == CUBLAS_STATUS_SUCCESS, "a GEMM on stream 0 runs");
  mock_rec_t r;
  CHECK(last_launch(&r) && mock_stream_is_legacy(r.stream), "on the legacy stream");
  CHECK(mock_bad() == 0, "no unknown handle reached the driver (%d)", mock_bad());
  return 0;
}
static tinynv_stream_t g_pts_stream[2];
static void *h2_gemm_thread(void *a) {
  int i = (int)(intptr_t)a;
  cublasHandle_t h;
  if (cublasCreate(&h) || cublasSetStream(h, cudaStreamPerThread) || gemm16(h)) return NULL;
  mock_rec_t r;
  for (int j = mock_nrec(); j-- > 0;) { r = mock_rec(j); if (r.kind == MOCK_LAUNCH && strstr(r.name, "gemm")) break; }
  g_pts_stream[i] = r.stream;
  cudaStreamSynchronize(cudaStreamPerThread);
  return NULL;
}
static int h2_cublas_per_thread(void) {
  pthread_t t;
  for (int i = 0; i < 2; i++) { pthread_create(&t, NULL, h2_gemm_thread, (void *)(intptr_t)i); pthread_join(t, NULL); }
  CHECK(g_pts_stream[0] && g_pts_stream[1], "both threads' GEMMs ran");
  CHECK(!mock_stream_is_legacy(g_pts_stream[0]), "cudaStreamPerThread is not the legacy stream");
  CHECK(mock_bad() == 0, "no unknown handle reached the driver (%d)", mock_bad());
  return 0;
}
static int h2_cudart_per_thread(void) {
  char *d = dmalloc(64), buf[64] = { 0 };
  CHECK(cudaMemcpyAsync(d, buf, 64, cudaMemcpyHostToDevice, cudaStreamPerThread) == cudaSuccess, "a copy on cudaStreamPerThread");
  mock_rec_t r = mock_rec(mock_nrec() - 1);
  CHECK(r.kind == MOCK_H2D && !mock_stream_is_legacy(r.stream), "ran on the thread's own stream, not the legacy one");
  return 0;
}
static int h2_unknown_stream(void) {
  CHECK(cudaStreamSynchronize((cudaStream_t)(uintptr_t)0x1234) == cudaErrorInvalidResourceHandle, "an unknown stream handle is refused");
  CHECK(mock_bad() == 0, "and never reaches the driver");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// H3: copy direction by ownership

static int h3_default_h2d(void) {
  char *d = dmalloc(64), src[64], back[64];
  for (int i = 0; i < 64; i++) src[i] = (char)i;
  CHECK(cudaMemcpy(d, src, 64, cudaMemcpyDefault) == cudaSuccess, "Default host-to-device");
  CHECK(cudaMemcpy(back, d, 64, cudaMemcpyDeviceToHost) == cudaSuccess && !memcmp(back, src, 64), "the bytes arrived");
  return 0;
}
static int h3_default_d2h(void) {
  char *d = dmalloc(64), src[64], back[64];
  for (int i = 0; i < 64; i++) src[i] = (char)(3 * i);
  CHECK(cudaMemcpy(d, src, 64, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  CHECK(cudaMemcpy(back, d, 64, cudaMemcpyDefault) == cudaSuccess && !memcmp(back, src, 64), "Default device-to-host");
  return 0;
}
static int h3_default_d2d(void) {
  setenv("TINYCUDART_D2D_KERNEL", "0", 1);   // the copy engine, which the recording driver executes (the copy kernel it only records)
  char *a = dmalloc(64), *b = dmalloc(64), src[64], back[64];
  for (int i = 0; i < 64; i++) src[i] = (char)(5 * i);
  CHECK(cudaMemcpy(a, src, 64, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  CHECK(cudaMemcpy(b, a, 64, cudaMemcpyDefault) == cudaSuccess, "Default device-to-device");
  CHECK(cudaMemcpy(back, b, 64, cudaMemcpyDeviceToHost) == cudaSuccess && !memcmp(back, src, 64), "the bytes arrived");
  return 0;
}
static int h3_invalid_kind(void) {
  char *d = dmalloc(64), buf[64];
  int before = mock_count(-1, 0);
  CHECK(cudaMemcpy(d, buf, 64, (enum cudaMemcpyKind)9) == cudaErrorInvalidMemcpyDirection, "kind 9 is cudaErrorInvalidMemcpyDirection");
  CHECK(cudaMemcpyAsync(d, buf, 64, (enum cudaMemcpyKind)-1, 0) == cudaErrorInvalidMemcpyDirection, "kind -1 too");
  CHECK(mock_count(-1, before) == 0 && mock_bad() == 0, "nothing reached the driver");
  return 0;
}
static int h3_kind_mismatch(void) {
  char a[64], b[64], *d = dmalloc(64);
  int before = mock_count(-1, 0);
  CHECK(cudaMemcpy(a, b, 64, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "HostToDevice with a host destination is refused");
  CHECK(cudaMemcpy(d, b, 64, cudaMemcpyDeviceToDevice) == cudaErrorInvalidValue, "DeviceToDevice with a host source is refused");
  CHECK(mock_count(-1, before) == 0 && mock_bad() == 0, "nothing reached the driver (%d bad)", mock_bad());
  return 0;
}
static int h3_off_end(void) {
  char *d = dmalloc(64), buf[128] = { 0 };
  int before = mock_count(-1, 0);
  CHECK(cudaMemcpy(d + 32, buf, 64, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "a copy that runs off its allocation is refused");
  CHECK(mock_count(-1, before) == 0 && mock_bad() == 0, "nothing reached the driver");
  return 0;
}
static int h3_memset_host(void) {
  char buf[64];
  CHECK(cudaMemset(buf, 0, 64) == cudaErrorInvalidValue, "a fill of host memory is refused");
  CHECK(mock_bad() == 0, "and never reaches the driver as a device address");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// H4: launch state per thread, init once

#define H4_THREADS 8
#define H4_ITERS 300
static void *h4_launcher(void *a) {
  unsigned t = (unsigned)(uintptr_t)a;
  for (unsigned i = 0; i < H4_ITERS; i++) {
    uint64_t arg = ((uint64_t)t << 32) | i;
    if (cudaConfigureCall(D3(t + 1, i + 1, 1), D3(32, 1, 1), 0, 0)) return (void *)1;
    if (cudaSetupArgument(&arg, 8, 0)) return (void *)1;
    if (cudaLaunch(&k_ok)) return (void *)1;
  }
  return NULL;
}
static int h4_classic_threads(void) {
  register_kernels();
  pthread_t t[H4_THREADS];
  for (unsigned i = 0; i < H4_THREADS; i++) pthread_create(&t[i], NULL, h4_launcher, (void *)(uintptr_t)i);
  int failed = 0;
  for (int i = 0; i < H4_THREADS; i++) { void *r; pthread_join(t[i], &r); failed += r != NULL; }
  CHECK(failed == 0, "%d threads saw a launch call fail", failed);
  int n = 0, wrong = 0;
  for (int i = 0; i < mock_nrec(); i++) {
    mock_rec_t r = mock_rec(i);
    if (r.kind != MOCK_LAUNCH) continue;
    n++;
    uint64_t arg; memcpy(&arg, r.params, 8);
    if (r.n != 8 || (arg >> 32) != r.g[0] - 1 || (arg & 0xffffffffu) != r.g[1] - 1) wrong++;
  }
  CHECK(n == H4_THREADS * H4_ITERS, "every launch ran (%d of %d)", n, H4_THREADS * H4_ITERS);
  CHECK(wrong == 0, "every launch carried its own thread's grid and argument (%d mixed)", wrong);
  return 0;
}
static void *h4_first_call(void *a) { (void)a; void *p; cudaMalloc(&p, 64); return NULL; }
static int h4_init_once(void) {
  setenv("MOCK_MODE", "slow", 1);
  pthread_t t[8];
  for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, h4_first_call, NULL);
  for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
  CHECK(mock_init_calls() == 1, "the driver was initialised once (%d)", mock_init_calls());
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// H5: GEMM arguments against cuBLAS's contract

static cublasHandle_t blas(void) { cublasHandle_t h = NULL; return cublasCreate(&h) == CUBLAS_STATUS_SUCCESS ? h : NULL; }
#define NO_LAUNCH(expr, want, what) do { int b_ = mock_count(MOCK_LAUNCH, 0); cublasStatus_t s_ = (expr); \
  CHECK(s_ == (want), "%s: status %d, want %d", what, (int)s_, (int)(want)); CHECK(mock_count(MOCK_LAUNCH, 0) == b_, "%s: nothing launched", what); } while (0)
static int h5_lda(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4096), *B = dmalloc(4096), *C = dmalloc(4096);
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 8, B, 16, &zero, C, 16), CUBLAS_STATUS_INVALID_VALUE, "lda < m");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_T, CUBLAS_OP_N, 16, 16, 8, &one, A, 4, B, 8, &zero, C, 16), CUBLAS_STATUS_INVALID_VALUE, "lda < k (transposed)");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 16, B, 16, &zero, C, 15), CUBLAS_STATUS_INVALID_VALUE, "ldc < m");
  return 0;
}
static int h5_negative(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4096);
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, -1, 16, 16, &one, A, 16, A, 16, &zero, A, 16), CUBLAS_STATUS_INVALID_VALUE, "m < 0");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, -4, &one, A, 16, A, 16, &zero, A, 16), CUBLAS_STATUS_INVALID_VALUE, "k < 0");
  NO_LAUNCH(cublasGemmStridedBatchedEx(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, A, CUDA_R_32F, 4, 16, A, CUDA_R_32F, 4, 16, &zero, A, CUDA_R_32F, 4, 16, -1,
                                       CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT), CUBLAS_STATUS_INVALID_VALUE, "batch < 0");
  return 0;
}
static int h5_null_scalars(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4096);
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, NULL, A, 4, A, 4, &zero, A, 4), CUBLAS_STATUS_INVALID_VALUE, "alpha NULL");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, A, 4, A, 4, NULL, A, 4), CUBLAS_STATUS_INVALID_VALUE, "beta NULL");
  return 0;
}
static int h5_extent(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(16 * 16 * 4), *B = dmalloc(16 * 16 * 4), *C = dmalloc(16 * 8 * 4), hostC[256];
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 16, B, 16, &zero, C, 16), CUBLAS_STATUS_INVALID_VALUE, "C smaller than m x n");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 16, B, 16, &zero, hostC, 16), CUBLAS_STATUS_INVALID_VALUE, "C in host memory");
  NO_LAUNCH(cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A + 8, 16, B, 16, &zero, A, 16), CUBLAS_STATUS_INVALID_VALUE, "A runs off its allocation");
  CHECK(mock_bad() == 0, "no host pointer reached the driver");
  return 0;
}
static int h5_strided_extent(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4 * 4 * 4 * 2);
  NO_LAUNCH(cublasSgemmStridedBatched(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, A, 4, 16, A, 4, 16, &zero, A, 4, 16, 3), CUBLAS_STATUS_INVALID_VALUE,
            "batch 3 of a 2-matrix buffer");
  NO_LAUNCH(cublasSgemmStridedBatched(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, A, 4, -16, A, 4, 16, &zero, A, 4, 16, 2), CUBLAS_STATUS_INVALID_VALUE,
            "a negative stride");
  return 0;
}
static int h5_bad_op(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4096);
  NO_LAUNCH(cublasSgemm(h, (cublasOperation_t)99, CUBLAS_OP_N, 4, 4, 4, &one, A, 4, A, 4, &zero, A, 4), CUBLAS_STATUS_INVALID_VALUE, "transa 99");
  return 0;
}
static int h5_null_handle(void) {
  float *A = dmalloc(4096);
  NO_LAUNCH(cublasSgemm(NULL, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, A, 4, A, 4, &zero, A, 4), CUBLAS_STATUS_NOT_INITIALIZED, "a NULL handle");
  return 0;
}
static int h5_batched_arrays(void) {
  cublasHandle_t h = blas();
  float *A = dmalloc(4096);
  const float *hostarr[2] = { A, A };
  NO_LAUNCH(cublasSgemmBatched(h, CUBLAS_OP_N, CUBLAS_OP_N, 4, 4, 4, &one, hostarr, 4, hostarr, 4, &zero, (float *const *)hostarr, 4, 2),
            CUBLAS_STATUS_INVALID_VALUE, "pointer arrays in host memory");
  CHECK(mock_bad() == 0, "never read as device memory");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M1: the fatbin reader

static int m1_null_fatbin(void) {
  void **h = __cudaRegisterFatBinary(NULL);
  __cudaRegisterFatBinaryEnd(h);
  __cudaUnregisterFatBinary(h);
  CHECK(1, "NULL is no image, not a crash");
  return 0;
}
// A cubin whose section-name table index and string-table offset lie: shstrndx past the section count, and a string
// table 1 GB away. macuda's reader followed both. The ELF is the whole buffer, so ASan sees any read past it.
static int m1_wild_section_table(void) {
  size_t eh = 64, elf_len = 64 + 2 * 64, len = 16 + eh + elf_len;
  unsigned char *f = calloc(1, len), *e = f + 16, *elf = e + eh;
  uint32_t u32; uint16_t u16; uint64_t u64;
  u32 = 0xBA55ED50u; memcpy(f, &u32, 4); u16 = 1; memcpy(f + 4, &u16, 2); u16 = 16; memcpy(f + 6, &u16, 2); u64 = eh + elf_len; memcpy(f + 8, &u64, 8);
  u16 = 2; memcpy(e, &u16, 2); u32 = (uint32_t)eh; memcpy(e + 4, &u32, 4); u64 = elf_len; memcpy(e + 8, &u64, 8); u32 = 120; memcpy(e + 28, &u32, 4);
  memcpy(elf, "\x7f" "ELF", 4); elf[4] = 2; elf[5] = 1; elf[6] = 1; elf[7] = 0x33;
  u32 = 120; memcpy(elf + 0x30, &u32, 4); u16 = 64; memcpy(elf + 0x34, &u16, 2);
  u64 = 64; memcpy(elf + 0x28, &u64, 8);                                     // section headers right after the ELF header
  u16 = 64; memcpy(elf + 0x3a, &u16, 2); u16 = 2; memcpy(elf + 0x3c, &u16, 2);
  u16 = 40; memcpy(elf + 0x3e, &u16, 2);                                     // shstrndx 40 of 2 sections
  u32 = 1; memcpy(elf + 64 + 4, &u32, 4);                                    // section 0: PROGBITS, name at offset 0
  u64 = (uint64_t)1 << 30; memcpy(elf + 128 + 24, &u64, 8);                  // section 1's offset: 1 GB away
  struct { int magic, version; const void *data; void *filename; } w = { 0x466243b1, 1, f, NULL };
  static char k;
  void **h = __cudaRegisterFatBinary(&w);
  __cudaRegisterFunction(h, &k, (char *)"k_lies", "k_lies", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFatBinaryEnd(h);
  CHECK(h != NULL, "registration returned (nothing read past the image)");
  u16 = 1; memcpy(elf + 0x3e, &u16, 2);                                      // a valid index, but the string table still 1 GB away
  void **h2 = __cudaRegisterFatBinary(&w);
  __cudaRegisterFatBinaryEnd(h2);
  CHECK(h2 != NULL, "and again with only the string table lying");
  CHECK(classic(&k, 1, 0, 0) == cudaSuccess, "the kernel registered by its exact name still launches");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M2: cudaSetupArgument

static int m2_wrap(void) {
  register_kernels();
  uint32_t v = 7;
  CHECK(cudaConfigureCall(D3(1, 1, 1), D3(1, 1, 1), 0, 0) == cudaSuccess, "configure");
  CHECK(cudaSetupArgument(&v, 4, SIZE_MAX - 3) == cudaErrorInvalidValue, "an offset that wraps is refused");
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(cudaLaunch(&k_ok) != cudaSuccess && mock_count(MOCK_LAUNCH, 0) == before, "and the launch with the argument missing is refused");
  return 0;
}
static int m2_large(void) {
  register_kernels();
  static unsigned char big[8000];
  memset(big, 0x5a, sizeof big);
  CHECK(cudaConfigureCall(D3(1, 1, 1), D3(1, 1, 1), 0, 0) == cudaSuccess, "configure");
  CHECK(cudaSetupArgument(big, sizeof big, 0) == cudaSuccess, "an 8000-byte argument fits CUDA's 32764-byte limit");
  CHECK(cudaLaunch(&k_ok) == cudaSuccess, "launch");
  mock_rec_t r;
  CHECK(last_launch(&r) && r.n == sizeof big && r.params[63] == 0x5a, "the driver got all 8000 bytes (%zu)", r.n);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M3: error codes

static int m3_oom(void) {
  void *p;
  CHECK(cudaMalloc(&p, (size_t)13 << 30) == cudaErrorMemoryAllocation, "out of device memory is cudaErrorMemoryAllocation");
  return 0;
}
static int m3_sync_result(void) {
  char *d = dmalloc(64), buf[64] = { 0 };
  CHECK(cudaMemcpy(d, buf, 64, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  mock_fail_next_sync();
  CHECK(cudaMemcpy(d, buf, 64, cudaMemcpyHostToDevice) != cudaSuccess, "a synchronous copy whose wait fails reports it");
  return 0;
}
static int m3_unresolved_kernel(void) {
  register_kernels();
  CHECK(classic(&k_missing, 1, 0, 0) == cudaErrorInvalidDeviceFunction, "a kernel with no device code is cudaErrorInvalidDeviceFunction (L10)");
  static char never;
  CHECK(classic(&never, 1, 0, 0) == cudaErrorInvalidDeviceFunction, "so is one never registered");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M4: launch attributes

static cudaError_t launch_ex(cudaLaunchAttribute *attrs, unsigned n, size_t dyn) {
  uint64_t a0 = 1; uint32_t a1 = 2;
  void *args[2] = { &a0, &a1 };
  cudaLaunchConfig_t c;
  memset(&c, 0, sizeof c);
  c.gridDim = D3(1, 1, 1); c.blockDim = D3(32, 1, 1); c.dynamicSmemBytes = dyn; c.attrs = attrs; c.numAttrs = n;
  return cudaLaunchKernelExC(&c, &k_ok, args);
}
static int m4_cluster(void) {
  register_kernels();
  cudaLaunchAttribute a; memset(&a, 0, sizeof a);
  a.id = cudaLaunchAttributeClusterDimension; a.val.clusterDim.x = 2; a.val.clusterDim.y = 1; a.val.clusterDim.z = 1;
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(launch_ex(&a, 1, 0) == cudaErrorNotSupported, "a 2-block cluster is refused");
  CHECK(mock_count(MOCK_LAUNCH, 0) == before, "and not launched without it");
  a.val.clusterDim.x = 1;
  CHECK(launch_ex(&a, 1, 0) == cudaSuccess, "a 1x1x1 cluster is what every launch is");
  a.id = cudaLaunchAttributeProgrammaticStreamSerialization; a.val.programmaticStreamSerializationAllowed = 1;
  CHECK(launch_ex(&a, 1, 0) == cudaSuccess, "programmatic serialisation is a hint an in-order queue satisfies (ggml's PDL)");
  return 0;
}
static int m4_cooperative(void) {
  register_kernels();
  cudaLaunchAttribute a; memset(&a, 0, sizeof a);
  a.id = cudaLaunchAttributeCooperative; a.val.cooperative = 1;
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(launch_ex(&a, 1, 0) == cudaErrorNotSupported && mock_count(MOCK_LAUNCH, 0) == before, "a cooperative launch is refused");
  return 0;
}
static int m4_dyn_smem(void) {
  register_kernels();
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(launch_ex(NULL, 0, 64 * 1024) == cudaErrorInvalidValue, "64 KB of dynamic shared memory without opting in is refused");
  CHECK(mock_count(MOCK_LAUNCH, 0) == before, "and not launched truncated");
  CHECK(cudaFuncSetAttribute(&k_ok, cudaFuncAttributeMaxDynamicSharedMemorySize, 64 * 1024) == cudaSuccess, "opt in");
  CHECK(launch_ex(NULL, 0, 64 * 1024) == cudaSuccess, "then it launches");
  return 0;
}
static int m4_funcattr(void) {
  register_kernels();
  CHECK(cudaFuncSetAttribute(&k_ok, cudaFuncAttributeMaxDynamicSharedMemorySize, -1) == cudaErrorInvalidValue, "a negative size is refused");
  CHECK(cudaFuncSetAttribute(&k_ok, cudaFuncAttributeRequiredClusterWidth, 2) == cudaErrorNotSupported, "a required cluster is refused");
  static char never;
  CHECK(cudaFuncSetAttribute(&never, cudaFuncAttributeMaxDynamicSharedMemorySize, 1024) == cudaErrorInvalidDeviceFunction, "an unknown function is refused");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M5: capture

static cudaStream_t stream_nb(void) { cudaStream_t s = NULL; cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking); return s; }
static int m5_two_captures(void) {
  cudaStream_t a = stream_nb(), b = stream_nb();
  char *d = dmalloc(64);
  CHECK(cudaStreamBeginCapture(a, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture on a");
  CHECK(cudaStreamBeginCapture(b, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture on b at the same time");
  CHECK(cudaMemsetAsync(d, 1, 64, a) == cudaSuccess && cudaMemsetAsync(d, 2, 32, b) == cudaSuccess && cudaMemsetAsync(d, 3, 16, b) == cudaSuccess, "work on both");
  cudaGraph_t ga = NULL, gb = NULL;
  CHECK(cudaStreamEndCapture(b, &gb) == cudaSuccess && cudaStreamEndCapture(a, &ga) == cudaSuccess, "both end");
  size_t na = 0, nb = 0;
  CHECK(cudaGraphGetNodes(ga, NULL, &na) == cudaSuccess && cudaGraphGetNodes(gb, NULL, &nb) == cudaSuccess && na == 1 && nb == 2,
        "each graph holds its own stream's work (%zu, %zu)", na, nb);
  CHECK(mock_count(MOCK_SET, 0) == 0, "nothing ran during the captures");
  return 0;
}
static int m5_global_unsafe(void) {
  cudaStream_t s = stream_nb();
  char *d = dmalloc(64), buf[64];
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeGlobal) == cudaSuccess, "global capture");
  void *p = NULL;
  CHECK(cudaMalloc(&p, 64) == cudaErrorStreamCaptureUnsupported, "cudaMalloc during a global capture is refused");
  CHECK(cudaMemcpy(d, buf, 64, cudaMemcpyHostToDevice) == cudaErrorStreamCaptureUnsupported, "so is a synchronous copy");
  cudaGraph_t g = NULL;
  CHECK(cudaStreamEndCapture(s, &g) == cudaErrorStreamCaptureInvalidated, "and the capture is invalidated");
  CHECK(mock_count(MOCK_H2D, 0) == 0, "the copy never ran");
  return 0;
}
static int m5_relaxed_allows(void) {
  cudaStream_t s = stream_nb();
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "relaxed capture");
  void *p = NULL;
  CHECK(cudaMalloc(&p, 64) == cudaSuccess, "cudaMalloc is allowed in relaxed mode");
  cudaGraph_t g = NULL;
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess && g, "the capture ends with a graph");
  return 0;
}
static int m5_peer_recorded(void) {
  setenv("TINYCUDART_D2D_KERNEL", "0", 1);   // the copy engine: a copy that ran is a MOCK_D2D record, one recorded is not
  cudaStream_t s = stream_nb();
  char *a = dmalloc(64), *b = dmalloc(64);
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture");
  CHECK(cudaMemcpyPeerAsync(b, 0, a, 0, 64, s) == cudaSuccess, "a peer copy");
  cudaGraph_t g = NULL; cudaGraphExec_t x = NULL;
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess, "end");
  int ran = mock_count(MOCK_D2D, 0) + mock_count(MOCK_LAUNCH, 0);
  CHECK(ran == 0, "the peer copy was recorded, not run during the capture (%d ran)", ran);
  CHECK(cudaGraphInstantiate(&x, g, 0) == cudaSuccess && cudaGraphLaunch(x, s) == cudaSuccess && cudaStreamSynchronize(s) == cudaSuccess, "replay");
  CHECK(mock_count(MOCK_D2D, 0) == 1, "the replay ran it (%d copies)", mock_count(MOCK_D2D, 0));
  return 0;
}
static int m5_nodes(void) {
  register_kernels();
  cudaStream_t s = stream_nb();
  char *d = dmalloc(64);
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture");
  CHECK(classic(&k_ok, 2, s, 1) == cudaSuccess && cudaMemsetAsync(d, 0, 64, s) == cudaSuccess, "a launch and a fill");
  cudaGraph_t g = NULL;
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess, "end");
  size_t n = 0;
  cudaGraphNode_t nodes[4] = { 0 };
  CHECK(cudaGraphGetNodes(g, NULL, &n) == cudaSuccess && n == 2, "two nodes (%zu)", n);
  n = 4;
  CHECK(cudaGraphGetNodes(g, nodes, &n) == cudaSuccess && n == 2 && nodes[0] && nodes[1] && !nodes[2], "two handles");
  enum cudaGraphNodeType t0, t1;
  CHECK(cudaGraphNodeGetType(nodes[0], &t0) == cudaSuccess && t0 == cudaGraphNodeTypeKernel, "a kernel node");
  CHECK(cudaGraphNodeGetType(nodes[1], &t1) == cudaSuccess && t1 == cudaGraphNodeTypeMemset, "a memset node");
  cudaKernelNodeAttrValue v;
  CHECK(cudaGraphKernelNodeGetAttribute(nodes[0], cudaLaunchAttributeClusterDimension, &v) == cudaSuccess &&
        v.clusterDim.x == 1 && v.clusterDim.y == 1 && v.clusterDim.z == 1, "its cluster is 1x1x1");
  return 0;
}
static int m5_end_recording(void) {
  setenv("MOCK_MODE", "graph", 1);
  register_kernels();
  cudaStream_t s = stream_nb();
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture");
  CHECK(classic(&k_ok, 1, s, 1) == cudaSuccess && classic(&k_refuse, 1, s, 2) == cudaSuccess, "two launches recorded");
  cudaGraph_t g = NULL; cudaGraphExec_t x = NULL;
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess && cudaGraphInstantiate(&x, g, 0) == cudaSuccess, "instantiate");
  CHECK(cudaGraphLaunch(x, s) != cudaSuccess, "the replay fails at the refused node");
  CHECK(!mock_any_recording(), "and the driver is not left recording");
  return 0;
}
static int m5_legacy_implicit(void) {
  cudaStream_t s = NULL;
  cudaStreamCreateWithFlags(&s, cudaStreamDefault);   // a blocking stream: ordered with the legacy stream
  char *d = dmalloc(64);
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture on a blocking stream");
  CHECK(cudaMemsetAsync(d, 0, 64, 0) == cudaErrorStreamCaptureImplicit, "work on the legacy stream would join it: refused");
  CHECK(mock_count(MOCK_SET, 0) == 0, "and not run");
  return 0;
}
static int m5_legacy_capture_refused(void) {
  CHECK(cudaStreamBeginCapture(0, cudaStreamCaptureModeRelaxed) == cudaErrorStreamCaptureUnsupported, "the legacy stream cannot be captured");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M6, M7: GEMM precision and the scalar kernel's index

static const char *gemm_kernel_for(cublasHandle_t h, int math, cublasComputeType_t ct) {
  static char name[128];
  float *A = dmalloc(4096), *B = dmalloc(4096), *C = dmalloc(4096);
  if (math >= 0) cublasSetMathMode(h, (cublasMath_t)math);
  if (cublasGemmEx(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, CUDA_R_32F, 16, B, CUDA_R_32F, 16, &zero, C, CUDA_R_32F, 16, ct, CUBLAS_GEMM_DEFAULT))
    return "(refused)";
  mock_rec_t r;
  snprintf(name, sizeof name, "%s", last_launch(&r) ? r.name : "(none)");
  return name;
}
static int m6_math(void) {
  cublasHandle_t h = blas();
  const char *k;
  k = gemm_kernel_for(h, CUBLAS_DEFAULT_MATH, CUBLAS_COMPUTE_32F);
  CHECK(!strcmp(k, "tinyblas_gemm_f32"), "default math, COMPUTE_32F: the f32 kernel (%s)", k);
  k = gemm_kernel_for(h, CUBLAS_DEFAULT_MATH, CUBLAS_COMPUTE_32F_PEDANTIC);
  CHECK(!strcmp(k, "tinyblas_gemm_f32"), "COMPUTE_32F_PEDANTIC: the f32 kernel (%s)", k);
  k = gemm_kernel_for(h, CUBLAS_TF32_TENSOR_OP_MATH, CUBLAS_COMPUTE_32F);
  CHECK(!strcmp(k, "tinyblas_gemm_f32_tc"), "TF32 math (ggml's): the TF32 kernel (%s)", k);
  k = gemm_kernel_for(h, CUBLAS_DEFAULT_MATH, CUBLAS_COMPUTE_32F_FAST_TF32);
  CHECK(!strcmp(k, "tinyblas_gemm_f32_tc"), "COMPUTE_32F_FAST_TF32: the TF32 kernel (%s)", k);
  return 0;
}
static int m6_setmathmode(void) {
  cublasHandle_t h = blas();
  CHECK(cublasSetMathMode(h, (cublasMath_t)77) == CUBLAS_STATUS_INVALID_VALUE, "an unknown math mode is refused");
  CHECK(cublasSetMathMode(h, CUBLAS_TF32_TENSOR_OP_MATH) == CUBLAS_STATUS_SUCCESS, "TF32 is accepted");
  return 0;
}
// M7: the embedded cubins are rebuilt from the fixed gemm.cu (toolchain/cubins.manifest), whose scalar kernel indexes
// in 64 bits, so the host guard that refused such a GEMM is gone: it reaches the scalar kernel. What the kernel does
// with the index is device code, checked by the manifest's source hash, not here.
static int m7_scalar_large(void) {
  cublasHandle_t h = blas();
  int lda = 1 << 30;   // A transposed, k=1 by m=3: (3-1)*lda + 1 elements, past INT_MAX
  float *A = dmalloc(((size_t)2 * lda + 64) * 4), *B = dmalloc(4096), *C = dmalloc(4096);
  CHECK(A != NULL, "an 8 GB operand");
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(cublasSgemm(h, CUBLAS_OP_T, CUBLAS_OP_N, 3, 3, 1, &one, A, lda, B, 1, &zero, C, 3) == CUBLAS_STATUS_SUCCESS,
        "the scalar kernel takes an operand past INT_MAX elements");
  CHECK(mock_count(MOCK_LAUNCH, 0) == before + 1 && strstr(mock_rec(mock_nrec() - 1).name, "tinyblas_gemm_f32"),
        "and launches it (%s)", mock_rec(mock_nrec() - 1).name);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// M8 .. M12

static int m8_hostpool(void) {
  void *p = NULL, *q = NULL, *r = NULL;
  CHECK(cudaMallocHost(&p, SIZE_MAX) == cudaErrorMemoryAllocation && !p, "SIZE_MAX bytes is out of memory");
  CHECK(cudaMallocHost(&q, 4096) == cudaSuccess && cudaMallocHost(&r, 4096) == cudaSuccess, "two pages");
  CHECK(q && r && q != r && (char *)q + 4096 <= (char *)r + 0 + ((char *)r < (char *)q ? 1 << 30 : 0), "distinct blocks");
  CHECK((char *)r >= (char *)q + 4096 || (char *)q >= (char *)r + 4096, "that do not overlap");
  return 0;
}
static int m9_free_first(void) {
  CHECK(cudaFree(NULL) == cudaSuccess, "cudaFree(0) as the first call initialises and succeeds");
  return 0;
}
static int m9_null_out(void) {
  CHECK(cudaMalloc(NULL, 16) == cudaErrorInvalidValue, "cudaMalloc(NULL)");
  CHECK(cudaGetDevice(NULL) == cudaErrorInvalidValue && cudaGetDeviceCount(NULL) == cudaErrorInvalidValue, "cudaGetDevice / Count (NULL)");
  CHECK(cudaStreamCreateWithFlags(NULL, 0) == cudaErrorInvalidValue, "cudaStreamCreateWithFlags(NULL)");
  CHECK(cudaGetDeviceProperties(NULL, 0) == cudaErrorInvalidValue, "cudaGetDeviceProperties(NULL)");
  CHECK(cudaDeviceGetAttribute(NULL, cudaDevAttrWarpSize, 0) == cudaErrorInvalidValue, "cudaDeviceGetAttribute(NULL)");
  CHECK(cudaDeviceCanAccessPeer(NULL, 0, 0) == cudaErrorInvalidValue, "cudaDeviceCanAccessPeer(NULL)");
  CHECK(cudaLaunchKernelExC(NULL, &k_ok, NULL) == cudaErrorInvalidValue, "cudaLaunchKernelExC(NULL config)");
  return 0;
}
static int m9_init_fail(void) {
  setenv("MOCK_MODE", "initfail", 1);
  void *p = NULL;
  CHECK(cudaMalloc(&p, 64) == cudaErrorNoDevice, "no device: cudaMalloc says so");
  CHECK(cudaFree(p) == cudaErrorNoDevice && cudaMallocHost(&p, 64) == cudaErrorNoDevice, "and so do cudaFree and cudaMallocHost");
  int n = 5;
  CHECK(cudaGetDeviceCount(&n) == cudaErrorNoDevice && n == 0, "zero devices, with cudaErrorNoDevice (L2)");
  cublasHandle_t h = (cublasHandle_t)&n;
  CHECK(cublasCreate(&h) == CUBLAS_STATUS_NOT_INITIALIZED && h == NULL, "cublasCreate: NOT_INITIALIZED and no handle (L13)");
  return 0;
}
static int m10_cublas_threads(void) {
  setenv("MOCK_MODE", "slow", 1);
  void *p; cudaMalloc(&p, 16);   // init first, so only cuBLAS's own lazy state races
  int loads = mock_module_loads();
  pthread_t t[4];
  for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, (void *(*)(void *))h2_gemm_thread, (void *)(intptr_t)(i & 1));
  for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
  CHECK(mock_module_loads() - loads == 1, "the GEMM cubin was loaded once (%d)", mock_module_loads() - loads);
  CHECK(g_pts_stream[0] && g_pts_stream[1], "and every thread's GEMM ran");
  return 0;
}
static int m11_null_optin(void) {
  setenv("MOCK_MODE", "null", 1);
  unsetenv("ICUDA_NULL_DEVICE");
  int n = 7;
  CHECK(cudaGetDeviceCount(&n) == cudaErrorNoDevice && n == 0, "the null device is no device unless asked for");
  return 0;
}
static int m11_null_optin_yes(void) {
  setenv("MOCK_MODE", "null", 1);
  setenv("ICUDA_NULL_DEVICE", "1", 1);
  int n = 0;
  CHECK(cudaGetDeviceCount(&n) == cudaSuccess && n == 1, "ICUDA_NULL_DEVICE=1 asks for it");
  return 0;
}
static int m12_attrs(void) {
  int v = 1;
  enum cudaDeviceAttr none[] = { cudaDevAttrUnifiedAddressing, cudaDevAttrCanMapHostMemory, cudaDevAttrConcurrentKernels,
                                 cudaDevAttrCanUseHostPointerForRegisteredMem, cudaDevAttrCooperativeLaunch };
  for (unsigned i = 0; i < sizeof none / sizeof none[0]; i++) {
    v = 1;
    CHECK(cudaDeviceGetAttribute(&v, none[i], 0) == cudaSuccess && v == 0, "attribute %d (not provided) is 0", (int)none[i]);
  }
  struct cudaDeviceProp p;
  CHECK(cudaGetDeviceProperties(&p, 0) == cudaSuccess, "props");
  CHECK(cudaDeviceGetAttribute(&v, cudaDevAttrMaxThreadsPerMultiProcessor, 0) == cudaSuccess && v == p.maxThreadsPerMultiProcessor,
        "props and attributes agree on threads per SM (%d, %d) (L1)", v, p.maxThreadsPerMultiProcessor);
  CHECK(p.unifiedAddressing == 0 && p.canMapHostMemory == 0 && p.concurrentKernels == 0, "props say the same");
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Low findings with an API-visible fix

static int l2_set_device(void) {
  CHECK(cudaSetDevice(1) == cudaErrorInvalidDevice && cudaSetDevice(0) == cudaSuccess, "only device 0 exists");
  return 0;
}
static int l3_event_destroy(void) {
  cudaEvent_t e;
  CHECK(cudaEventCreateWithFlags(&e, cudaEventDisableTiming) == cudaSuccess, "create");
  int before = mock_event_destroys();
  CHECK(cudaEventDestroy(e) == cudaSuccess && mock_event_destroys() == before + 1, "cudaEventDestroy destroys the driver's event");
  return 0;
}
static int l4_flags(void) {
  cudaStream_t s; cudaEvent_t e;
  CHECK(cudaStreamCreateWithFlags(&s, 0x80) == cudaErrorInvalidValue, "unknown stream flags are refused");
  CHECK(cudaEventCreateWithFlags(&e, 0x80) == cudaErrorInvalidValue, "unknown event flags are refused");
  return 0;
}
static int l5_error_strings(void) {
  CHECK(!strcmp(cudaGetErrorString(cudaErrorInvalidMemcpyDirection), "invalid copy direction for memcpy"), "a named string");
  CHECK(!strcmp(cudaGetErrorString(cudaErrorStreamCaptureUnsupported), "operation not permitted when stream is capturing"), "another");
  CHECK(!strcmp(cudaGetErrorString(cudaErrorLaunchFailure), "unspecified launch failure"), "and the sticky one");
  return 0;
}
static int l6_occupancy(void) {
  register_kernels();
  int n = -1;
  CHECK(cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(&n, &k_ok, 0, 0, 0) == cudaErrorInvalidValue, "block size 0 is refused, not divided by");
  CHECK(cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(&n, &k_ok, 256, 0, 0) == cudaSuccess && n > 0 && n <= 6,
        "256 threads: at most 1536/256 blocks (%d)", n);
  return 0;
}
static int l7_pcibus(void) {
  char buf[16];
  CHECK(cudaDeviceGetPCIBusId(buf, -1, 0) == cudaErrorInvalidValue && cudaDeviceGetPCIBusId(buf, 0, 0) == cudaErrorInvalidValue, "len <= 0 is refused");
  return 0;
}
static int l9_unregister(void) {
  register_kernels();
  CHECK(classic(&k_ok, 1, 0, 0) == cudaSuccess, "launches while registered");
  __cudaUnregisterFatBinary(g_mod);
  int before = mock_count(MOCK_LAUNCH, 0);
  CHECK(classic(&k_ok, 1, 0, 0) == cudaErrorInvalidDeviceFunction && mock_count(MOCK_LAUNCH, 0) == before, "not after its module is unloaded");
  return 0;
}
static int l11_2d_overflow(void) {
  char *d = dmalloc(4096), buf[64];
  CHECK(cudaMemcpy2DAsync(d, SIZE_MAX / 2, buf, 16, 16, 4, cudaMemcpyHostToDevice, 0) == cudaErrorInvalidValue, "a pitch whose extent overflows is refused");
  CHECK(cudaMemcpy2DAsync(d, 2048, buf, 16, 16, 4, cudaMemcpyHostToDevice, 0) == cudaErrorInvalidValue, "an extent past the allocation is refused");
  CHECK(mock_bad() == 0, "nothing wild reached the driver");
  return 0;
}
static int l12_splitk_reset(void) {
  cublasHandle_t h = blas();
  void *A = dmalloc(2048 * 2048 * 2), *B = dmalloc(2048 * 32 * 2), *C = dmalloc(2048 * 32 * 4);
  setenv("MOCK_REFUSE", "tc2k", 1);
  cublasStatus_t s1 = cublasGemmEx(h, CUBLAS_OP_T, CUBLAS_OP_N, 2048, 32, 2048, &one, A, CUDA_R_16BF, 2048, B, CUDA_R_16BF, 2048, &zero, C, CUDA_R_32F, 2048,
                                   CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT);
  unsetenv("MOCK_REFUSE");
  CHECK(s1 != CUBLAS_STATUS_SUCCESS, "the split launch was refused");
  int sets = mock_count(MOCK_SET, 0);
  CHECK(cublasGemmEx(h, CUBLAS_OP_T, CUBLAS_OP_N, 2048, 32, 2048, &one, A, CUDA_R_16BF, 2048, B, CUDA_R_16BF, 2048, &zero, C, CUDA_R_32F, 2048,
                     CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT) == CUBLAS_STATUS_SUCCESS, "the next split GEMM runs");
  CHECK(mock_count(MOCK_SET, 0) == sets + 1, "after the counters were zeroed again (%d fills)", mock_count(MOCK_SET, 0) - sets);
  return 0;
}
static int l15_func_attrs(void) {
  register_kernels();
  struct cudaFuncAttributes a;
  CHECK(cudaFuncGetAttributes(&a, &k_ok) == cudaSuccess, "attributes");
  CHECK(a.constSizeBytes == 0 && a.ptxVersion == 120 && a.numRegs == 32, "from the image's metadata (const %zu, ptx %d)", a.constSizeBytes, a.ptxVersion);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// cuBLAS type table and cuBLASLt attributes (verifier findings on 91947b5)

// stderr of fn, into out (NUL-terminated)
static void capture_stderr(void (*fn)(void), char *out, size_t cap) {
  char path[] = "/tmp/icuda-cap.XXXXXX";
  int fd = mkstemp(path);
  out[0] = 0;
  if (fd < 0) return;
  unlink(path);
  fflush(stderr);
  int saved = dup(2);
  dup2(fd, 2);
  fn();
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  lseek(fd, 0, SEEK_SET);
  ssize_t n = read(fd, out, cap - 1);
  out[n > 0 ? n : 0] = 0;
  close(fd);
}
static int count_of(const char *hay, const char *needle) { int c = 0; for (const char *q = hay; (q = strstr(q, needle)); q++) c++; return c; }
static cublasStatus_t gemm_ex_types(cublasHandle_t h, cudaDataType ab, cudaDataType c, cublasComputeType_t ct) {
  static const uint16_t one_h = 0x3c00, zero_h = 0;
  float *A = dmalloc(4096), *B = dmalloc(4096), *C = dmalloc(4096);
  int half = ct == CUBLAS_COMPUTE_16F || ct == CUBLAS_COMPUTE_16F_PEDANTIC;
  return cublasGemmEx(h, CUBLAS_OP_T, CUBLAS_OP_N, 8, 8, 8, half ? (const void *)&one_h : (const void *)&one, A, ab, 8, B, ab, 8,
                      half ? (const void *)&zero_h : (const void *)&zero, C, c, 8, ct, CUBLAS_GEMM_DEFAULT);
}
static int gemm_types_table(void) {
  cublasHandle_t h = blas();
  struct { cudaDataType ab, c; cublasComputeType_t ct; const char *what; } refused[] = {
    { CUDA_R_32F, CUDA_R_16F, CUBLAS_COMPUTE_32F, "f32 into f16 C" }, { CUDA_R_32F, CUDA_R_16BF, CUBLAS_COMPUTE_32F, "f32 into bf16 C" },
    { CUDA_R_16BF, CUDA_R_16F, CUBLAS_COMPUTE_32F, "bf16 into f16 C" }, { CUDA_R_16F, CUDA_R_16BF, CUBLAS_COMPUTE_32F, "f16 into bf16 C" },
    { CUDA_R_32F, CUDA_R_16F, CUBLAS_COMPUTE_32F_FAST_TF32, "f32 FAST_TF32 into f16 C" },
  }, served[] = {   // what ggml-cuda passes (shim/docs/gemm-types.md)
    { CUDA_R_32F, CUDA_R_32F, CUBLAS_COMPUTE_32F, "f32" }, { CUDA_R_16F, CUDA_R_16F, CUBLAS_COMPUTE_16F, "f16 COMPUTE_16F" },
    { CUDA_R_16F, CUDA_R_32F, CUBLAS_COMPUTE_32F, "f16 into f32" }, { CUDA_R_16BF, CUDA_R_16BF, CUBLAS_COMPUTE_32F, "bf16" },
    { CUDA_R_16BF, CUDA_R_32F, CUBLAS_COMPUTE_32F, "bf16 into f32" }, { CUDA_R_16F, CUDA_R_16F, CUBLAS_COMPUTE_32F, "f16 COMPUTE_32F into f16" },
  };
  for (unsigned i = 0; i < sizeof refused / sizeof refused[0]; i++)
    NO_LAUNCH(gemm_ex_types(h, refused[i].ab, refused[i].c, refused[i].ct), CUBLAS_STATUS_NOT_SUPPORTED, refused[i].what);
  for (unsigned i = 0; i < sizeof served / sizeof served[0]; i++) {
    int b = mock_count(MOCK_LAUNCH, 0);
    cublasStatus_t st = gemm_ex_types(h, served[i].ab, served[i].c, served[i].ct);
    CHECK(st == CUBLAS_STATUS_SUCCESS && mock_count(MOCK_LAUNCH, 0) > b, "%s is served (status %d)", served[i].what, (int)st);
  }
  return 0;
}
static cublasStatus_t g_int8[2];
static void int8_twice(void) {
  cublasHandle_t h = blas();
  for (int i = 0; i < 2; i++) g_int8[i] = gemm_ex_types(h, CUDA_R_8I, CUDA_R_32I, CUBLAS_COMPUTE_32I);
}
static int gemm_types_logged(void) {
  static char out[1 << 14];
  capture_stderr(int8_twice, out, sizeof out);
  CHECK(g_int8[0] == CUBLAS_STATUS_NOT_SUPPORTED && g_int8[1] == CUBLAS_STATUS_NOT_SUPPORTED, "an int8 GemmEx is NOT_SUPPORTED (%d, %d)", g_int8[0], g_int8[1]);
  CHECK(count_of(out, "type combination") == 1, "and says so once (%d times)", count_of(out, "type combination"));
  return 0;
}
static int lt_attributes(void) {
  cublasLtMatmulDesc_t op = NULL; cublasLtMatrixLayout_t l = NULL;
  CHECK(cublasLtMatmulDescCreate(&op, CUBLAS_COMPUTE_32F, CUDA_R_32F) == CUBLAS_STATUS_SUCCESS &&
        cublasLtMatrixLayoutCreate(&l, CUDA_R_32F, 8, 8, 8) == CUBLAS_STATUS_SUCCESS, "descriptors");
  cublasOperation_t tr = CUBLAS_OP_T; int32_t cnt = 2; int64_t stride = 64; const float *sp = &one;
  // what ggml-cuda's fp8.cu sets
  CHECK(cublasLtMatmulDescSetAttribute(op, CUBLASLT_MATMUL_DESC_TRANSA, &tr, sizeof tr) == CUBLAS_STATUS_SUCCESS, "TRANSA");
  CHECK(cublasLtMatmulDescSetAttribute(op, CUBLASLT_MATMUL_DESC_B_SCALE_POINTER, &sp, sizeof sp) == CUBLAS_STATUS_SUCCESS, "B_SCALE_POINTER");
  CHECK(cublasLtMatrixLayoutSetAttribute(l, CUBLASLT_MATRIX_LAYOUT_BATCH_COUNT, &cnt, sizeof cnt) == CUBLAS_STATUS_SUCCESS &&
        cublasLtMatrixLayoutSetAttribute(l, CUBLASLT_MATRIX_LAYOUT_STRIDED_BATCH_OFFSET, &stride, sizeof stride) == CUBLAS_STATUS_SUCCESS, "batch count and stride");
  // unknown attributes and wrong sizes
  CHECK(cublasLtMatmulDescSetAttribute(op, (cublasLtMatmulDescAttributes_t)9, &tr, sizeof tr) == CUBLAS_STATUS_INVALID_VALUE, "desc attribute 9 (undefined)");
  CHECK(cublasLtMatmulDescSetAttribute(op, (cublasLtMatmulDescAttributes_t)999, &tr, sizeof tr) == CUBLAS_STATUS_INVALID_VALUE, "desc attribute 999");
  CHECK(cublasLtMatrixLayoutSetAttribute(l, (cublasLtMatrixLayoutAttribute_t)99, &cnt, sizeof cnt) == CUBLAS_STATUS_INVALID_VALUE, "layout attribute 99");
  CHECK(cublasLtMatmulDescSetAttribute(op, CUBLASLT_MATMUL_DESC_TRANSA, &stride, sizeof stride) == CUBLAS_STATUS_INVALID_VALUE, "TRANSA with 8 bytes");
  CHECK(cublasLtMatrixLayoutSetAttribute(l, CUBLASLT_MATRIX_LAYOUT_STRIDED_BATCH_OFFSET, &cnt, sizeof cnt) == CUBLAS_STATUS_INVALID_VALUE, "a stride in 4 bytes");
  cublasLtMatrixLayoutDestroy(l); cublasLtMatmulDescDestroy(op);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Unsupported entry points fail loudly: a non-success status, and one log line per entry point however often called.
// shim/tools/coverage.sh checks every symbol marked stub in shim/docs/api-status is named in this case.

static int stubs_fail_loud(void) {
  register_kernels();
  char path[] = "/tmp/icuda-stubs.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  unlink(path);
  fflush(stderr);
  int saved = dup(2);
  dup2(fd, 2);
  int bad = 0;
  char buf[64];
  for (int round = 0; round < 2; round++) {
    void *p = NULL; dim3 g = D3(1, 1, 1);
    bad += cudaLaunchCooperativeKernel(&k_ok, g, g, NULL, 0, 0) == cudaSuccess;
    bad += cudaHostRegister(buf, sizeof buf, 0) == cudaSuccess;
    bad += cudaHostGetDevicePointer(&p, buf, 0) == cudaSuccess;
    bad += cudaMallocManaged(&p, 64, 1) == cudaSuccess;
    bad += cudaDeviceEnablePeerAccess(0, 0) == cudaSuccess;
    __cudaRegisterVar(g_mod, buf, buf, "var", 0, 4, 0, 0);
    cublasLtHandle_t lt = NULL; cublasLtMatmulHeuristicResult_t hr; int ret = 0;
    cublasLtCreate(&lt);
    bad += cublasLtMatmulAlgoGetHeuristic(lt, NULL, NULL, NULL, NULL, NULL, NULL, 1, &hr, &ret) == CUBLAS_STATUS_SUCCESS;
    bad += cublasLtMatmul(lt, NULL, &one, NULL, NULL, NULL, NULL, &zero, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0) == CUBLAS_STATUS_SUCCESS;
    cublasLtDestroy(lt);
  }
  fflush(stderr);
  dup2(saved, 2);
  CHECK(bad == 0, "%d stub calls returned success", bad);
  static char out[1 << 16];
  lseek(fd, 0, SEEK_SET);
  ssize_t n = read(fd, out, sizeof out - 1);
  out[n > 0 ? n : 0] = 0;
  const char *names[] = { "cudaLaunchCooperativeKernel", "cudaHostRegister", "cudaHostGetDevicePointer", "cudaMallocManaged",
                          "cudaDeviceEnablePeerAccess", "__cudaRegisterVar", "cublasLtMatmulAlgoGetHeuristic", "cublasLtMatmul " };
  for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
    int count = 0;
    for (const char *q = out; (q = strstr(q, names[i])); q++) count++;
    CHECK(count == 1, "%s said once (%d times)", names[i], count);
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------------------------------

static const shim_case_t cases[] = {
  { "h1_success_keeps_error", "H1", RED, h1_success_keeps_error },
  { "h1_per_thread", "H1", RED, h1_per_thread },
  { "h1_refused_launch_surfaces", "H1", RED, h1_refused_launch_surfaces },
  { "h1_sticky", "H1", RED, h1_sticky },
  { "drv_lost_sticky", "drv", RED, drv_lost_sticky },
  { "h2_cublas_stream_zero", "H2", RED, h2_cublas_stream_zero },
  { "h2_cublas_per_thread", "H2", RED, h2_cublas_per_thread },
  { "h2_cudart_per_thread", "H2", RED, h2_cudart_per_thread },
  { "h2_unknown_stream", "H2", RED, h2_unknown_stream },
  { "h3_default_h2d", "H3", RED, h3_default_h2d },
  { "h3_default_d2h", "H3", RED, h3_default_d2h },
  { "h3_default_d2d", "H3", RED, h3_default_d2d },
  { "h3_invalid_kind", "H3", RED, h3_invalid_kind },
  { "h3_kind_mismatch", "H3", RED, h3_kind_mismatch },
  { "h3_off_end", "H3", RED, h3_off_end },
  { "h3_memset_host", "H3", RED, h3_memset_host },
  { "h4_classic_threads", "H4", RED, h4_classic_threads },
  { "h4_init_once", "H4", RED, h4_init_once },
  { "h5_lda", "H5", RED, h5_lda },
  { "h5_negative", "H5", RED, h5_negative },
  { "h5_null_scalars", "H5", RED, h5_null_scalars },
  { "h5_extent", "H5", RED, h5_extent },
  { "h5_strided_extent", "H5", RED, h5_strided_extent },
  { "h5_bad_op", "H5", RED, h5_bad_op },
  { "h5_null_handle", "H5", RED, h5_null_handle },
  { "h5_batched_arrays", "H5", RED, h5_batched_arrays },
  { "m1_null_fatbin", "M1", RED, m1_null_fatbin },
  { "m1_wild_section_table", "M1", RED, m1_wild_section_table },
  { "m2_wrap", "M2", RED, m2_wrap },
  { "m2_large", "M2", RED, m2_large },
  { "m3_oom", "M3", RED, m3_oom },
  { "m3_sync_result", "M3", RED, m3_sync_result },
  { "m3_unresolved_kernel", "M3/L10", RED, m3_unresolved_kernel },
  { "m4_cluster", "M4", RED, m4_cluster },
  { "m4_cooperative", "M4", RED, m4_cooperative },
  { "m4_dyn_smem", "M4", RED, m4_dyn_smem },
  { "m4_funcattr", "M4", RED, m4_funcattr },
  { "m5_two_captures", "M5", RED, m5_two_captures },
  { "m5_global_unsafe", "M5", RED, m5_global_unsafe },
  { "m5_relaxed_allows", "M5", GREEN, m5_relaxed_allows },
  { "m5_peer_recorded", "M5", RED, m5_peer_recorded },
  { "m5_nodes", "M5", RED, m5_nodes },
  { "m5_end_recording", "M5", RED, m5_end_recording },
  { "m5_legacy_implicit", "M5", RED, m5_legacy_implicit },
  { "m5_legacy_capture_refused", "M5", RED, m5_legacy_capture_refused },
  { "m6_math", "M6", RED, m6_math },
  { "m6_setmathmode", "M6", RED, m6_setmathmode },
  { "m7_scalar_large", "M7", GREEN, m7_scalar_large },
  { "m8_hostpool", "M8", RED, m8_hostpool },
  { "m9_free_first", "M9", RED, m9_free_first },
  { "m9_null_out", "M9", RED, m9_null_out },
  { "m9_init_fail", "M9", RED, m9_init_fail },
  { "m10_cublas_threads", "M10", RED, m10_cublas_threads },
  { "m11_null_optin", "M11", RED, m11_null_optin },
  { "m11_null_optin_yes", "M11", GREEN, m11_null_optin_yes },
  { "m12_attrs", "M12", RED, m12_attrs },
  { "l2_set_device", "L2", RED, l2_set_device },
  { "l3_event_destroy", "L3", RED, l3_event_destroy },
  { "l4_flags", "L4", RED, l4_flags },
  { "l5_error_strings", "L5", RED, l5_error_strings },
  { "l6_occupancy", "L6", RED, l6_occupancy },
  { "l7_pcibus", "L7", RED, l7_pcibus },
  { "l9_unregister", "L9", RED, l9_unregister },
  { "l11_2d_overflow", "L11", RED, l11_2d_overflow },
  { "l12_splitk_reset", "L12", RED, l12_splitk_reset },
  { "l15_func_attrs", "L15", RED, l15_func_attrs },
  { "gemm_types_table", "V-L4", RED, gemm_types_table },
  { "gemm_types_logged", "V-L2", RED, gemm_types_logged },
  { "lt_attributes", "V-L3", RED, lt_attributes },
  { "stubs_fail_loud", "stubs", RED, stubs_fail_loud },
};

int main(int argc, char **argv) {
  return run_cases("findings", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
