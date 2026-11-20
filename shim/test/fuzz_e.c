// shim/test/fuzz_e.c - `make fuzz-e`: a deterministic loop (fixed seed) over the shim's two input-parsing surfaces, built
// with ASan and UBSan, on the recording driver. New file (no macuda origin). Audit E/F H5 and M1.
//  1. GEMM arguments: random shapes, transposes, leading dimensions, strides, batch counts and operand pointers (inside,
//     straddling or past a device allocation, host memory, NULL) through cublasSgemm and cublasSgemmStridedBatched,
//     against an oracle written here from cuBLAS's documented contract. A refused call must have reached the driver with
//     nothing (mock_count of every record kind unchanged); an accepted one must have launched.
//  2. Fatbin and cubin parsing: the embedded copy1d cubin wrapped as clang wraps one, with random bytes of the fatbin
//     header, entry header and ELF header/section table overwritten and the length cut at random. The fatbin's header
//     and size fields are then fixed to the buffer (a fatbin has no length of its own outside them), and icudart_extract_cubin,
//     icudart_pick_image and icudart_cubin_kernels must stay inside the buffer (ASan) and return a sub-range of it.
// Usage: fuzz_e [iterations]   (default 20000 of each; the count run is printed and 0 fails)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cuda_runtime_api.h>
#include <cublas_v2.h>
#include "mock_tinynv.h"

int icudart_pick_image(const void *, size_t, unsigned, const void **, size_t *, unsigned *);
int icudart_extract_cubin(const void *, unsigned, const void **, size_t *, unsigned *);
int icudart_cubin_kernels(const void *, size_t, char ***);
void icudart_free_names(char **, int);
extern unsigned char icudart_cubin_copy1d[];
extern unsigned int icudart_cubin_copy1d_len;

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }
static int pick(int n) { return (int)(rnd() % (uint64_t)n); }
static int fails;
#define FAIL(...) do { if (fails++ < 20) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- 1. GEMM arguments

enum { NBUF = 3 };
static const size_t buf_bytes[NBUF] = { 4096, 64 * 1024, 1 << 20 };
static char *bufs[NBUF];
static float host_mem[4096];

typedef struct { const float *p; int dev; size_t avail; } operand_t;   // avail: bytes from p to its allocation's end
static operand_t random_operand(void) {
  operand_t o = { NULL, 0, 0 };
  int r = pick(20);
  if (r == 0) return o;                                                       // NULL
  if (r == 1) { o.p = host_mem + pick(64); return o; }                        // host memory
  int b = pick(NBUF);
  size_t off = (size_t)pick((int)(buf_bytes[b] / 4) + 8) * 4;                 // inside, or up to 8 floats past the end
  o.p = (const float *)(bufs[b] + off); o.dev = off < buf_bytes[b]; o.avail = o.dev ? buf_bytes[b] - off : 0;
  return o;
}
static int rand_dim(void) { int r = pick(16); return r == 0 ? -pick(3) - 1 : r == 1 ? 0 : r < 12 ? pick(40) + 1 : pick(300) + 1; }
static int rand_ld(int need) { int r = pick(8); return r == 0 ? need - pick(3) - 1 : r == 1 ? 0 : need + (r < 6 ? 0 : pick(64)); }
static cublasOperation_t rand_op(void) { int r = pick(12); return r == 0 ? (cublasOperation_t)(3 + pick(5)) : (cublasOperation_t)(r % 3); }
static long long rand_stride(void) { int r = pick(8); return r == 0 ? -(long long)pick(100) - 1 : r == 1 ? 0 : pick(4096); }

// cuBLAS's contract for C = alpha op(A) op(B) + beta C, column-major, alpha/beta read on the host
static int max1(int v) { return v > 1 ? v : 1; }
static long long span(long long rows, long long cols, long long ld, int batch, long long stride) {   // elements; -1: invalid
  if (!rows || !cols || !batch) return 0;
  long long e = (cols - 1) * ld + rows;
  if (batch > 1) { if (stride < 0) return -1; e += (long long)(batch - 1) * stride; }
  return e;
}
static int fits(operand_t o, long long elems) { return elems == 0 || (elems > 0 && o.dev && (unsigned long long)elems * 4 <= o.avail); }
static cublasStatus_t oracle(cublasOperation_t ta, cublasOperation_t tb, int m, int n, int k, int lda, int ldb, int ldc, int batch,
                             long long sA, long long sB, long long sC, const float *alpha, const float *beta, operand_t A, operand_t B, operand_t C) {
  int opok = (ta == CUBLAS_OP_N || ta == CUBLAS_OP_T || ta == CUBLAS_OP_C) && (tb == CUBLAS_OP_N || tb == CUBLAS_OP_T || tb == CUBLAS_OP_C);
  if (!opok || m < 0 || n < 0 || k < 0 || batch < 0 || !alpha || !beta) return CUBLAS_STATUS_INVALID_VALUE;
  if (lda < max1(ta == CUBLAS_OP_N ? m : k) || ldb < max1(tb == CUBLAS_OP_N ? k : n) || ldc < max1(m)) return CUBLAS_STATUS_INVALID_VALUE;
  if (!m || !n || !batch) return CUBLAS_STATUS_SUCCESS;
  long long ea = span(ta == CUBLAS_OP_N ? m : k, ta == CUBLAS_OP_N ? k : m, lda, batch, sA);
  long long eb = span(tb == CUBLAS_OP_N ? k : n, tb == CUBLAS_OP_N ? n : k, ldb, batch, sB);
  long long ec = span(m, n, ldc, batch, sC);
  if (k && (!fits(A, ea) || !fits(B, eb))) return CUBLAS_STATUS_INVALID_VALUE;
  if (!fits(C, ec)) return CUBLAS_STATUS_INVALID_VALUE;
  return CUBLAS_STATUS_SUCCESS;
}

static int gemm_fuzz(cublasHandle_t h, int iters) {
  static const float one = 1.f, zero = 0.f;
  int ran = 0, accepted = 0;
  for (int it = 0; it < iters; it++) {
    cublasOperation_t ta = rand_op(), tb = rand_op();
    int m = rand_dim(), n = rand_dim(), k = rand_dim();
    int lda = rand_ld(ta == CUBLAS_OP_N ? m : k), ldb = rand_ld(tb == CUBLAS_OP_N ? k : n), ldc = rand_ld(m);
    operand_t A = random_operand(), B = random_operand(), C = random_operand();
    const float *alpha = pick(30) ? &one : NULL, *beta = pick(30) ? &zero : NULL;
    int strided = pick(3) == 0;
    int batch = strided ? pick(5) - (pick(10) == 0) : 1;
    long long sA = strided ? rand_stride() : 0, sB = strided ? rand_stride() : 0, sC = strided ? rand_stride() : 0;
    cublasStatus_t want = oracle(ta, tb, m, n, k, lda, ldb, ldc, batch, sA, sB, sC, alpha, beta, A, B, C);
    int before = mock_count(-1, 0);
    cublasStatus_t got = strided
      ? cublasSgemmStridedBatched(h, ta, tb, m, n, k, alpha, A.p, lda, sA, B.p, ldb, sB, beta, (float *)C.p, ldc, sC, batch)
      : cublasSgemm(h, ta, tb, m, n, k, alpha, A.p, lda, B.p, ldb, beta, (float *)C.p, ldc);
    int records = mock_count(-1, before);
    ran++;
    if (got != want)
      FAIL("gemm %d: %s ta=%d tb=%d m=%d n=%d k=%d lda=%d ldb=%d ldc=%d batch=%d sA=%lld sB=%lld sC=%lld A%s B%s C%s: status %d, oracle %d", it,
           strided ? "strided" : "single", ta, tb, m, n, k, lda, ldb, ldc, batch, sA, sB, sC, A.dev ? "" : "(not device)", B.dev ? "" : "(not device)",
           C.dev ? "" : "(not device)", got, want);
    else if (want != CUBLAS_STATUS_SUCCESS && records)
      FAIL("gemm %d: refused with status %d but %d driver records were made", it, want, records);
    else if (want == CUBLAS_STATUS_SUCCESS && m && n && batch && !records)
      FAIL("gemm %d: accepted a %dx%d GEMM and launched nothing", it, m, n);
    accepted += want == CUBLAS_STATUS_SUCCESS;
  }
  if (mock_bad()) FAIL("%d wild handles or pointers reached the driver", mock_bad());
  printf("fuzz-e gemm: %d iterations, %d accepted, %d refused\n", ran, accepted, ran - accepted);
  return ran;
}

// ---- 2. fatbin and cubin parsing

static void put16(unsigned char *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }
static int inside(const void *p, size_t n, const unsigned char *b, size_t len) {
  const unsigned char *q = p;
  return q >= b && q <= b + len && n <= (size_t)(b + len - q);
}

static int fatbin_fuzz(int iters) {
  const unsigned char *cubin = icudart_cubin_copy1d;
  size_t clen = icudart_cubin_copy1d_len;
  size_t eh = 64, full = 16 + eh + clen;
  unsigned char *seed = calloc(1, full);
  put32(seed, 0xBA55ED50u); put16(seed + 4, 1); put16(seed + 6, 16); put64(seed + 8, eh + clen);
  put16(seed + 16, 2); put32(seed + 20, (uint32_t)eh); put64(seed + 24, clen); put32(seed + 44, 120);
  memcpy(seed + 16 + eh, cubin, clen);
  // the ELF header's section-table fields, where a lie sends a reader off the end
  uint64_t shoff; memcpy(&shoff, cubin + 0x28, 8);
  int ran = 0, images = 0, kernels = 0;
  for (int it = 0; it < iters; it++) {
    size_t len = pick(4) ? full : (size_t)pick((int)full) + 1;
    unsigned char *b = malloc(len);
    memcpy(b, seed, len);
    int muts = 1 + pick(6);
    for (int j = 0; j < muts; j++) {
      size_t at;
      int where = pick(5);
      if (where == 0) at = (size_t)pick(16 + (int)eh);                                     // fatbin and entry headers
      else if (where == 1) at = 16 + eh + (size_t)pick(64);                               // the ELF header
      else if (where == 2 && shoff < clen) at = 16 + eh + shoff + (size_t)pick(64 * 8);   // the first section headers
      else at = (size_t)pick((int)len);
      if (at >= len) continue;
      int r = pick(4);
      b[at] = r == 0 ? 0xff : r == 1 ? 0 : (unsigned char)rnd();
    }
    if (len >= 16) {   // header size + fatbin size bound the walk (clang's fatbin has no other length): keep them to the buffer
      uint16_t hs; memcpy(&hs, b + 6, 2);
      if (hs > len) { hs = 16; put16(b + 6, hs); }
      put64(b + 8, len - hs);
    }
    const void *out = NULL; size_t olen = 0; unsigned n = 0;
    struct { int magic, version; const void *data; void *filename; } w = { 0x466243b1, 1, b, NULL };
    int rc = len >= 16 && *(uint32_t *)(void *)b == 0xBA55ED50u ? icudart_extract_cubin(&w, pick(2) ? 120 : 86, &out, &olen, &n) : -1;
    if (rc == 0 && !inside(out, olen, b, len)) FAIL("fatbin %d: extract_cubin returned bytes outside the buffer", it);
    if (rc == 0) {
      images++;
      char **names = NULL;
      int nk = icudart_cubin_kernels(out, olen, &names);
      if (nk > 0) { kernels += nk; icudart_free_names(names, nk); }
    }
    rc = icudart_pick_image(b + (len > 16 + eh ? 16 + eh : 0), len > 16 + eh ? len - 16 - eh : len, pick(2) ? 120 : 86, &out, &olen, &n);
    if (rc == 0 && !inside(out, olen, b, len)) FAIL("fatbin %d: pick_image returned bytes outside the buffer", it);
    free(b);
    ran++;
  }
  free(seed);
  printf("fuzz-e fatbin: %d iterations, %d images extracted, %d kernel names read\n", ran, images, kernels);
  return ran;
}

int main(int argc, char **argv) {
  if (getenv("TINYNV_SOCKET") || getenv("TINYNV_PCI")) { fprintf(stderr, "fuzz_e: run under env -u TINYNV_SOCKET -u TINYNV_PCI\n"); return 2; }
  int iters = argc > 1 ? atoi(argv[1]) : 20000;
  setvbuf(stdout, NULL, _IONBF, 0);
  cublasHandle_t h;
  if (cublasCreate(&h) != CUBLAS_STATUS_SUCCESS) { printf("FAIL: cublasCreate\n"); return 1; }
  for (int i = 0; i < NBUF; i++)
    if (cudaMalloc((void **)&bufs[i], buf_bytes[i]) != cudaSuccess) { printf("FAIL: cudaMalloc\n"); return 1; }
  int g = gemm_fuzz(h, iters), f = fatbin_fuzz(iters);
  printf("fuzz-e: seed 0x9e3779b97f4a7c15, %d + %d iterations, %d failure(s)\n", g, f, fails);
  return fails || !g || !f ? 1 : 0;
}
