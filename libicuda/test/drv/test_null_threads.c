// Written for module D (D-M6, D-H9): four threads launch, copy and synchronise through the public API on the null device
// (TINYNV_SOCKET empty), each on its own stream and its own allocation, then all four on one stream, built with
// ThreadSanitizer by `make test-tsan`.
// What it holds the driver to: the null path's shared state (the device's one-time announcement, the module's kernels)
// is touched race-free, and every copy round-trips. The card path's locking (g_lock, the yielding waits) is
// test_exec_threads.c's, on the exec itself.
//   usage: test_null_threads <vecadd cubin>
#include "tinynv.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
#define THREADS 4
static atomic_int bad;
static tinynv_device_t dev;
static void *api_worker(void *arg) {
  tinynv_kernel_t k = arg;
  tinynv_stream_t s;
  if (tinynv_stream_create(dev, &s) != TINYNV_OK) { atomic_fetch_add(&bad, 1); return NULL; }
  tinynv_devptr_t p;
  if (tinynv_malloc(dev, 4096, &p) != TINYNV_OK) { atomic_fetch_add(&bad, 1); return NULL; }
  uint8_t host[4096];
  memset(host, 0x5a, sizeof host);
  struct { unsigned long long a, b, c; int n; } args = {p, p, p, 1};
  for (int i = 0; i < 20; i++) {
    if (tinynv_launch(s, k, 1, 1, 1, 32, 1, 1, 0, &args, 28) != TINYNV_OK ||
        tinynv_memcpy_htod(s, p, host, sizeof host) != TINYNV_OK || tinynv_memcpy_dtoh(s, host, p, sizeof host) != TINYNV_OK ||
        tinynv_stream_sync(s) != TINYNV_OK || host[4095] != 0x5a) {
      atomic_fetch_add(&bad, 1);
      return NULL;
    }
  }
  return NULL;
}
// Four threads launching on ONE stream, each recording an event on it between launches: the null device's launch
// count (what an event records) is shared state. It was incremented, and the event read it, outside g_lock - a data
// race ThreadSanitizer reports (shim/docs/README.md's driver request; `make test-tsan` runs this under TSan).
static tinynv_stream_t shared;
static void *shared_worker(void *arg) {
  tinynv_kernel_t k = arg;
  tinynv_event_t e;
  if (tinynv_event_create(dev, &e) != TINYNV_OK) { atomic_fetch_add(&bad, 1); return NULL; }
  struct { unsigned long long a, b, c; int n; } args = {0, 0, 0, 0};
  for (int i = 0; i < 50; i++)
    if (tinynv_launch(shared, k, 1, 1, 1, 32, 1, 1, 0, &args, 28) != TINYNV_OK || tinynv_event_record(e, shared) != TINYNV_OK) {
      atomic_fetch_add(&bad, 1);
      break;
    }
  tinynv_event_destroy(e);
  return NULL;
}
static void arm_null(const char *cubin_path) {
  FILE *f = fopen(cubin_path, "rb");
  if (!f) { CHECK(0, "null: %s cannot be opened", cubin_path); return; }
  static uint8_t cubin[1 << 20];
  size_t len = fread(cubin, 1, sizeof cubin, f);
  fclose(f);
  tinynv_module_t mod;
  tinynv_kernel_t k;
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK || tinynv_module_load(dev, cubin, len, &mod) != TINYNV_OK ||
      tinynv_get_kernel(mod, "vecadd", &k) != TINYNV_OK) {
    CHECK(0, "null: setup: %s", tinynv_last_error());
    return;
  }
  atomic_store(&bad, 0);
  pthread_t w[THREADS];
  for (int i = 0; i < THREADS; i++) pthread_create(&w[i], NULL, api_worker, k);
  for (int i = 0; i < THREADS; i++) pthread_join(w[i], NULL);
  CHECK(!atomic_load(&bad), "null: %d threads failed: %s", atomic_load(&bad), tinynv_last_error());
  if (tinynv_stream_create(dev, &shared) != TINYNV_OK) { CHECK(0, "null: shared stream"); return; }
  for (int i = 0; i < THREADS; i++) pthread_create(&w[i], NULL, shared_worker, k);
  for (int i = 0; i < THREADS; i++) pthread_join(w[i], NULL);
  CHECK(!atomic_load(&bad), "null: %d threads failed on one stream: %s", atomic_load(&bad), tinynv_last_error());
  tinynv_stream_destroy(shared);
}


int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <vecadd cubin>\n", argv[0]); return 2; }
  arm_null(argv[1]);
  printf(fails ? "%d of %d checks failed\n" : "null threads: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
