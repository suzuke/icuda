// Written for module D (D-M2): launch geometry is validated as CUDA validates it, on the null device (the checks run
// before the device is asked anything). threads = bx * by * bz was an unsigned product, so (1024, 1024, 4096) and
// (32768, 32768, 4) wrapped to 0 and passed the per-block bound; a zero block or grid dimension was not refused at all.
//
// PRE-REGISTERED (before the fix): the two wrapping blocks and the four zero dimensions are accepted (6 checks fail);
// the controls pass on both builds.
//   usage: test_launch_geometry <vecadd cubin>
#include "tinynv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <vecadd cubin>\n", argv[0]); return 2; }
  FILE *f = fopen(argv[1], "rb");
  if (!f) { perror("open"); return 2; }
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  void *cubin = malloc((size_t)len);
  if (!cubin || fread(cubin, 1, (size_t)len, f) != (size_t)len) { perror("read"); return 2; }
  fclose(f);
  tinynv_device_t dev;
  tinynv_module_t mod;
  tinynv_kernel_t k;
  tinynv_stream_t s;
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK ||
      tinynv_module_load(dev, cubin, (size_t)len, &mod) != TINYNV_OK || tinynv_get_kernel(mod, "vecadd", &k) != TINYNV_OK ||
      tinynv_stream_create(dev, &s) != TINYNV_OK) {
    printf("setup: %s\n", tinynv_last_error());
    return 2;
  }
  struct { unsigned long long a, b, c; int n; } args = {0, 0, 0, 1};
  static const struct { unsigned g[3], b[3]; int ok; const char *what; } cases[] = {
    {{4, 1, 1}, {64, 1, 1}, 1, "control: 4 x 64"},
    {{1, 1, 1}, {1024, 1, 1}, 1, "control: 1024 threads"},
    {{1, 1, 1}, {1024, 1024, 4096}, 0, "a block of 2^32 threads (the product wraps to 0)"},
    {{1, 1, 1}, {32768, 32768, 4}, 0, "a block of 2^32 threads that fits every field (wraps to 0)"},
    {{1, 1, 1}, {0, 1, 1}, 0, "a block with x 0"},
    {{1, 1, 1}, {64, 0, 1}, 0, "a block with y 0"},
    {{0, 1, 1}, {64, 1, 1}, 0, "a grid with x 0"},
    {{1, 1, 0}, {64, 1, 1}, 0, "a grid with z 0"},
    {{1, 1, 1}, {1025, 1, 1}, 0, "control: 1025 threads"},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    tinynv_status_t rc = tinynv_launch(s, k, cases[i].g[0], cases[i].g[1], cases[i].g[2], cases[i].b[0], cases[i].b[1],
                                       cases[i].b[2], 0, &args, 28);
    CHECK((rc == TINYNV_OK) == cases[i].ok, "%s: %s (rc %d: %s)", cases[i].what, rc == TINYNV_OK ? "accepted" : "refused",
          (int)rc, rc == TINYNV_OK ? "" : tinynv_last_error());
  }
  printf(fails ? "%d of %d checks failed\n" : "launch geometry: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
