// shim/test/threads.c - the shim from many threads at once, on the recording driver; `make test-shim-tsan` runs it under
// ThreadSanitizer (halt_on_error), `make test` and `make test-asan` plain and under ASan/UBSan. New file (no macuda
// origin). Audit E/F H1, H2, H4, M10 and the "shared state without locks" cross-cut: per-thread errors and launch
// configuration, the per-thread default stream, the allocation and stream registries, kernel lookup, cuBLAS handles and
// lazy module load, and captures on several streams, all concurrently.
// Each thread tags its launches (grid x = thread + 1, argument = thread << 32 | iteration), so a launch issued with
// another thread's configuration or argument is counted, not just a crash.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cuda_runtime_api.h>
#include <cublas_v2.h>
#include "mock_tinynv.h"
#include "fixture.h"

void **__cudaRegisterFatBinary(void *fat);
void __cudaRegisterFatBinaryEnd(void **h);
void __cudaRegisterFunction(void **h, const char *hostFun, char *devFun, const char *name, int tl, void *a, void *b, void *c, void *d, int *e);
cudaError_t cudaConfigureCall(dim3 grid, dim3 block, size_t sh, cudaStream_t s);
cudaError_t cudaSetupArgument(const void *arg, size_t size, size_t offset);
cudaError_t cudaLaunch(const void *func);

enum { THREADS = 8, ITERS = 200 };
static char k_tag;
static int fails;
static pthread_mutex_t g_fail_lock = PTHREAD_MUTEX_INITIALIZER;
static void fail(const char *what, unsigned t, unsigned i, int code) {
  pthread_mutex_lock(&g_fail_lock);
  if (fails++ < 10) printf("  FAIL: thread %u iteration %u: %s (%d)\n", t, i, what, code);
  pthread_mutex_unlock(&g_fail_lock);
}
static dim3 D3(unsigned x, unsigned y, unsigned z) { dim3 d; d.x = x; d.y = y; d.z = z; return d; }

static void *worker(void *arg) {
  unsigned t = (unsigned)(uintptr_t)arg;
  cudaStream_t s = NULL;
  cublasHandle_t h = NULL;
  float *A = NULL, *C = NULL;
  int e;
  if ((e = cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking))) { fail("stream create", t, 0, e); return NULL; }
  if ((e = cublasCreate(&h)) || (e = cublasSetStream(h, (t & 1) ? s : cudaStreamPerThread))) { fail("cublas setup", t, 0, e); return NULL; }
  if ((e = cudaMalloc((void **)&A, 16 * 16 * 4)) || (e = cudaMalloc((void **)&C, 16 * 16 * 4))) { fail("malloc", t, 0, e); return NULL; }
  const float one = 1.f, zero = 0.f;
  float host[64];
  for (unsigned i = 0; i < ITERS; i++) {
    uint64_t tag = ((uint64_t)t << 32) | i;
    // classic ABI: configure, argument, launch - the per-thread frame (H4)
    if ((e = cudaConfigureCall(D3(t + 1, 1, 1), D3(32, 1, 1), 0, (i & 1) ? s : 0)) || (e = cudaSetupArgument(&tag, 8, 0)) || (e = cudaLaunch(&k_tag)))
      fail("classic launch", t, i, e);
    // launch with arguments by pointer
    uint64_t a0 = tag; uint32_t a1 = i;
    void *args[2] = { &a0, &a1 };
    cudaLaunchConfig_t c;
    memset(&c, 0, sizeof c);
    c.gridDim = D3(t + 1, 1, 1); c.blockDim = D3(64, 1, 1); c.stream = cudaStreamPerThread;
    if ((e = cudaLaunchKernelExC(&c, &k_tag, args))) fail("cudaLaunchKernelExC", t, i, e);
    // copies on the thread's streams, and registry churn
    for (int j = 0; j < 64; j++) host[j] = (float)(t * 1000 + i + j);
    if ((e = cudaMemcpyAsync(A, host, sizeof host, cudaMemcpyHostToDevice, s))) fail("copy in", t, i, e);
    float back[64];
    if ((e = cudaMemcpyAsync(back, A, sizeof back, cudaMemcpyDefault, s)) || (e = cudaStreamSynchronize(s))) fail("copy out", t, i, e);
    else if (memcmp(back, host, sizeof host)) fail("copy round trip", t, i, 0);
    void *p = NULL;
    if ((e = cudaMalloc(&p, 4096 + i)) || (e = cudaFree(p))) fail("malloc/free churn", t, i, e);
    // a GEMM on a per-thread handle (on the per-thread stream for even threads: H2)
    if ((e = cublasSgemm(h, CUBLAS_OP_N, CUBLAS_OP_N, 16, 16, 16, &one, A, 16, A, 16, &zero, C, 16))) fail("Sgemm", t, i, e);
    // every 50 iterations a capture on the thread's own stream, instantiated and replayed
    if (i % 50 == 0) {
      cudaGraph_t g = NULL; cudaGraphExec_t x = NULL;
      if ((e = cudaStreamBeginCapture(s, cudaStreamCaptureModeThreadLocal)) || (e = cudaMemsetAsync(C, 0, 64, s)) ||
          (e = cudaStreamEndCapture(s, &g)) || (e = cudaGraphInstantiate(&x, g, 0)) || (e = cudaGraphLaunch(x, s)) ||
          (e = cudaStreamSynchronize(s)) || (e = cudaGraphExecDestroy(x)) || (e = cudaGraphDestroy(g)))
        fail("capture", t, i, e);
    }
    // a refusal on this thread is this thread's error only (H1)
    char tmp[8];
    if (cudaMemcpy(tmp, tmp, 8, (enum cudaMemcpyKind)9) != cudaErrorInvalidMemcpyDirection) fail("invalid kind", t, i, 0);
    if ((e = cudaGetLastError()) != cudaErrorInvalidMemcpyDirection) fail("own last error", t, i, e);
    if ((e = cudaGetLastError()) != cudaSuccess) fail("cleared", t, i, e);
  }
  cudaDeviceSynchronize();
  cublasDestroy(h);
  cudaFree(A); cudaFree(C);
  cudaStreamDestroy(s);
  return NULL;
}

int main(void) {
  if (getenv("TINYNV_SOCKET") || getenv("TINYNV_PCI")) { fprintf(stderr, "threads: run under env -u TINYNV_SOCKET -u TINYNV_PCI\n"); return 2; }
  make_fatbin();
  void **mod = __cudaRegisterFatBinary(&g_wrap);
  __cudaRegisterFunction(mod, &k_tag, (char *)"k_tag", "k_tag", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFatBinaryEnd(mod);
  pthread_t th[THREADS];
  for (unsigned t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, worker, (void *)(uintptr_t)t);
  for (unsigned t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
  int n = 0, mixed = 0;
  for (int i = 0; i < mock_nrec(); i++) {
    mock_rec_t r = mock_rec(i);
    if (r.kind != MOCK_LAUNCH || strcmp(r.name, "k_tag")) continue;
    n++;
    uint64_t tag; memcpy(&tag, r.params, 8);
    if ((tag >> 32) != r.g[0] - 1) mixed++;
  }
  if (n != THREADS * ITERS * 2) { printf("  FAIL: %d tagged launches, want %d\n", n, THREADS * ITERS * 2); fails++; }
  if (mixed) { printf("  FAIL: %d launches carried another thread's argument\n", mixed); fails++; }
  if (mock_bad()) { printf("  FAIL: %d unknown handles or wrong-side pointers reached the driver\n", mock_bad()); fails++; }
  if (mock_module_loads() < 1) { printf("  FAIL: no module loaded\n"); fails++; }
  printf("threads: %d threads x %d iterations, %d tagged launches, %d GEMM launches, %d failure(s)\n", THREADS, ITERS, n,
         mock_count(MOCK_LAUNCH, 0) - n, fails);
  return fails ? 1 : 0;
}
