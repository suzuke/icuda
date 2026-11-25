// Written for module D (D-M6, D-H9)
#include "tinynv_internal.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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


static void nap_us(long us) { struct timespec t = {us / 1000000, (us % 1000000) * 1000}; nanosleep(&t, NULL); }
static atomic_int epoch, draining, launch_inside, stop_launch;
static int hook_inside, hook_overlap, hook_n;
static int drain_slowly(tinynv_module_t m) {
  (void)m;
  atomic_fetch_add(&epoch, 1);
  atomic_fetch_add(&draining, 1);
  if (hook_inside) hook_overlap++;
  hook_inside = 1;
  nap_us(20000);
  hook_inside = 0;
  hook_n++;
  atomic_fetch_sub(&draining, 1);
  atomic_fetch_add(&epoch, 1);
  return 0;
}
static void *launcher(void *arg) {
  tinynv_kernel_t k = arg;
  tinynv_stream_t s;
  if (tinynv_stream_create(dev, &s) != TINYNV_OK) { atomic_fetch_add(&bad, 1); return NULL; }
  struct { unsigned long long a, b, c; int n; } args = {0, 0, 0, 0};
  while (!atomic_load(&stop_launch)) {
    int e1 = atomic_load(&epoch), inside = atomic_load(&draining);
    if (tinynv_launch(s, k, 1, 1, 1, 32, 1, 1, 0, &args, 28) != TINYNV_OK) { atomic_fetch_add(&bad, 1); break; }
    int e2 = atomic_load(&epoch);
    if (inside && e1 == e2) atomic_fetch_add(&launch_inside, 1);
    nap_us(200);
  }
  tinynv_stream_destroy(s);
  return NULL;
}
#define UNLOADS 6
static const uint8_t *unload_img;
static size_t unload_len;
static void *unloader(void *arg) {
  (void)arg;
  for (int i = 0; i < UNLOADS; i++) {
    tinynv_module_t m;
    if (tinynv_module_load(dev, unload_img, unload_len, &m) != TINYNV_OK || tinynv_module_unload(m) != TINYNV_OK) {
      atomic_fetch_add(&bad, 1);
      return NULL;
    }
  }
  return NULL;
}
static void arm_unload(const char *cubin_path) {
  FILE *f = fopen(cubin_path, "rb");
  if (!f) { CHECK(0, "unload: %s cannot be opened", cubin_path); return; }
  static uint8_t cubin[1 << 20];
  size_t len = fread(cubin, 1, sizeof cubin, f);
  fclose(f);
  unload_img = cubin;
  unload_len = len;
  tinynv_module_t mod;
  tinynv_kernel_t k;
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK || tinynv_module_load(dev, cubin, len, &mod) != TINYNV_OK ||
      tinynv_get_kernel(mod, "vecadd", &k) != TINYNV_OK) {
    CHECK(0, "unload: setup: %s", tinynv_last_error());
    return;
  }
  int (*saved)(tinynv_module_t) = tinynv_module_unload_drain;
  tinynv_module_unload_drain = drain_slowly;
  atomic_store(&bad, 0);
  atomic_store(&stop_launch, 0);
  pthread_t l[2], u[2];
  for (int i = 0; i < 2; i++) pthread_create(&l[i], NULL, launcher, k);
  nap_us(2000);
  for (int i = 0; i < 2; i++) pthread_create(&u[i], NULL, unloader, NULL);
  for (int i = 0; i < 2; i++) pthread_join(u[i], NULL);
  atomic_store(&stop_launch, 1);
  for (int i = 0; i < 2; i++) pthread_join(l[i], NULL);
  tinynv_module_unload_drain = saved;
  CHECK(!atomic_load(&bad), "unload: a load, unload or launch failed: %s", tinynv_last_error());
  CHECK(hook_n == 2 * UNLOADS, "unload: the drain was asked %d times for %d unloads", hook_n, 2 * UNLOADS);
  CHECK(!hook_overlap, "unload: %d unloads drained while another unload was draining", hook_overlap);
  CHECK(!atomic_load(&launch_inside), "unload: %d launches took and gave back the driver lock while an unload was draining",
        atomic_load(&launch_inside));
}

static atomic_int hold_in, hold_go, hold_calls;
static int drain_holding(tinynv_module_t m) {
  (void)m;
  atomic_fetch_add(&hold_calls, 1);
  atomic_store(&hold_in, 1);
  while (!atomic_load(&hold_go)) nap_us(1000);
  return 0;
}
static void *holder(void *arg) {
  if (tinynv_module_unload(arg) != TINYNV_OK) atomic_fetch_add(&bad, 1);
  return NULL;
}
static void on_alarm(int sig) { (void)sig; _exit(42); }
static icd_dev_t fork_card;
static void fork_unload_once(const char *mode, const uint8_t *cubin, size_t len) {
  tinynv_module_t held, child_mod;
  if (tinynv_module_load(dev, cubin, len, &held) != TINYNV_OK || tinynv_module_load(dev, cubin, len, &child_mod) != TINYNV_OK) {
    CHECK(0, "forkunload %s: load: %s", mode, tinynv_last_error());
    return;
  }
  atomic_store(&hold_in, 0);
  atomic_store(&hold_go, 0);
  atomic_store(&bad, 0);
  int (*saved)(tinynv_module_t) = tinynv_module_unload_drain;
  tinynv_module_unload_drain = drain_holding;
  pthread_t t;
  pthread_create(&t, NULL, holder, held);
  while (!atomic_load(&hold_in)) nap_us(1000);
  int calls = atomic_load(&hold_calls);
  pid_t p = fork();
  if (p == 0) {
    signal(SIGALRM, on_alarm);
    alarm(2);
    tinynv_status_t st = tinynv_module_unload(child_mod);
    _exit(st != TINYNV_OK ? 1 : atomic_load(&hold_calls) != calls ? 3 : 0);
  }
  int ws = 0;
  if (p > 0) waitpid(p, &ws, 0);
  atomic_store(&hold_go, 1);
  pthread_join(t, NULL);
  tinynv_module_unload_drain = saved;
  int code = p > 0 && WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
  CHECK(code != 42, "forkunload %s: the forked child's unload did not return in 2 s (the parent's thread held g_lock at the fork)", mode);
  CHECK(code != 3, "forkunload %s: the forked child's unload ran the drain", mode);
  CHECK(code == 0, "forkunload %s: the forked child's unload ended with code %d", mode, code);
  CHECK(!atomic_load(&bad), "forkunload %s: the parent's unload failed: %s", mode, tinynv_last_error());
  CHECK(atomic_load(&hold_calls) == calls, "forkunload %s: the drain ran %d times after the fork", mode, atomic_load(&hold_calls) - calls);
  tinynv_module_unload(child_mod);
}
static void arm_forkunload(const char *cubin_path) {
  FILE *f = fopen(cubin_path, "rb");
  if (!f) { CHECK(0, "forkunload: %s cannot be opened", cubin_path); return; }
  static uint8_t cubin[1 << 20];
  size_t len = fread(cubin, 1, sizeof cubin, f);
  fclose(f);
  if (tinynv_init() != TINYNV_OK || tinynv_device_get(&dev, 0) != TINYNV_OK) { CHECK(0, "forkunload: setup: %s", tinynv_last_error()); return; }
  fork_unload_once("null", cubin, len);
  fork_card = (icd_dev_t){.name = "test card", .gen = atomic_load(&icd_proc_gen), .owner = getpid(), .timeout_ms = ICD_TIMEOUT_DEFAULT_MS};
  tinynv_test_attach(&fork_card);
  fork_unload_once("card", cubin, len);
  tinynv_test_attach(NULL);
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <vecadd cubin> [unload|forkunload]\n", argv[0]); return 2; }
  if (argc > 2 && !strcmp(argv[2], "unload")) arm_unload(argv[1]);
  else if (argc > 2 && !strcmp(argv[2], "forkunload")) arm_forkunload(argv[1]);
  else arm_null(argv[1]);
  printf(fails ? "%d of %d checks failed\n" : "null threads: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
