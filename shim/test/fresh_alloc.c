// Written for iCuda (no macuda origin)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <cuda_runtime_api.h>

#define PATTERN 0x5c
#define READ_CHUNK ((size_t)64 << 20)

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static int ok(cudaError_t e, const char *what) {
  if (e == cudaSuccess) return 1;
  printf("fresh_alloc: %s: CUDA error %d (%s)\n", what, (int)e, cudaGetErrorString(e));
  return 0;
}

static int warm_up(void) {
  void *p = NULL;
  if (!ok(cudaMalloc(&p, 1 << 20), "warm-up cudaMalloc")) return 0;
  return ok(cudaFree(p), "warm-up cudaFree");
}

static void *alloc_timed(size_t n, const char *tag) {
  void *p = NULL;
  double t0 = now_ms();
  cudaError_t e = cudaMalloc(&p, n);
  double t1 = now_ms();
  if (!ok(e, "cudaMalloc")) return NULL;
  printf("fresh_alloc: %s cudaMalloc %zu MiB took %.1f ms\n", tag, n >> 20, t1 - t0);
  return p;
}

static int fill(void *p, size_t n) {
  if (!ok(cudaMemset(p, PATTERN, n), "cudaMemset pattern") || !ok(cudaDeviceSynchronize(), "sync after fill")) return 0;
  unsigned char probe[4096];
  size_t m = n < sizeof probe ? n : sizeof probe;
  if (!ok(cudaMemcpy(probe, (char *)p + (n - m), m, cudaMemcpyDeviceToHost), "probe readback")) return 0;
  for (size_t i = 0; i < m; i++)
    if (probe[i] != PATTERN) { printf("fresh_alloc: the fill did not land (byte %zu of the tail is %#x)\n", i, probe[i]); return 0; }
  return 1;
}

static int scan(const void *p, size_t n, const char *tag) {
  unsigned char *h = malloc(n < READ_CHUNK ? n : READ_CHUNK);
  if (!h) { printf("fresh_alloc: no host memory to read back\n"); return 0; }
  size_t nonzero = 0, pattern = 0;
  double t0 = now_ms();
  for (size_t off = 0; off < n; off += READ_CHUNK) {
    size_t m = n - off < READ_CHUNK ? n - off : READ_CHUNK;
    memset(h, 0xee, m);
    if (!ok(cudaMemcpy(h, (const char *)p + off, m, cudaMemcpyDeviceToHost), "readback")) { free(h); return 0; }
    for (size_t i = 0; i < m; i++) { nonzero += h[i] != 0; pattern += h[i] == PATTERN; }
  }
  free(h);
  printf("fresh_alloc: %s %zu MiB read back in %.0f ms: %zu non-zero bytes, %zu of them the earlier pattern %#x\n", tag,
         n >> 20, now_ms() - t0, nonzero, pattern, PATTERN);
  return nonzero == 0;
}

int main(int argc, char **argv) {
  if (argc != 3 || (strcmp(argv[1], "fill") && strcmp(argv[1], "check") && strcmp(argv[1], "reuse"))) {
    fprintf(stderr, "usage: %s fill|check|reuse <MiB>\n", argv[0]);
    return 2;
  }
  size_t n = (size_t)strtoull(argv[2], NULL, 10) << 20;
  if (!n) { fprintf(stderr, "fresh_alloc: give a size of at least 1 MiB\n"); return 2; }
  if (!warm_up()) return 1;
  struct cudaDeviceProp prop;
  if (!ok(cudaGetDeviceProperties(&prop, 0), "cudaGetDeviceProperties")) return 1;
  printf("fresh_alloc: device 0: %s (sm_%d%d)\n", prop.name, prop.major, prop.minor);

  void *z = (void *)1;
  if (!ok(cudaMalloc(&z, 0), "cudaMalloc of 0 bytes")) return 1;
  if (z) { printf("fresh_alloc: cudaMalloc of 0 bytes gave %p, not NULL\n", z); return 1; }

  void *p = alloc_timed(n, argv[1]);
  if (!p) return 1;
  if (!strcmp(argv[1], "fill")) {
    if (!fill(p, n)) return 1;
    printf("fresh_alloc: fill %zu MiB with %#x done; exiting without freeing\n", n >> 20, PATTERN);
    return 0;
  }
  if (!strcmp(argv[1], "check")) {
    int clean = scan(p, n, "check");
    printf("fresh_alloc: check %s\n", clean ? "PASS: a fresh allocation reads all zero" : "FAIL: a fresh allocation holds earlier bytes");
    return clean ? 0 : 1;
  }
  if (!fill(p, n) || !ok(cudaFree(p), "cudaFree")) return 1;
  void *q = alloc_timed(n, "reuse");
  if (!q) return 1;
  printf("fresh_alloc: reuse got %s address\n", q == p ? "the same" : "a different");
  int clean = scan(q, n, "reuse");
  printf("fresh_alloc: reuse %s\n", clean ? "PASS: memory freed and allocated again reads all zero" : "FAIL: memory freed and allocated again holds earlier bytes");
  return clean ? 0 : 1;
}
