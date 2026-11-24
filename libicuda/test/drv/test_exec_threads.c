// Written for module D (D-M6, D-H9)
#include "exec_harness.h"
#include <time.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static void u(void *a) { pthread_mutex_unlock((pthread_mutex_t *)a); }
static void l(void *a) { pthread_mutex_lock((pthread_mutex_t *)a); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static void nap_us(long us) { struct timespec t = {0, us * 1000}; nanosleep(&t, NULL); }
static int lock_within(double s) {
  double end = now() + s;
  while (pthread_mutex_trylock(&mu)) { if (now() > end) return 0; nap_us(100); }
  return 1;
}


static void trim(void) { pthread_mutex_lock(&h_mu); nev = 0; nplaced = 0; pthread_mutex_unlock(&h_mu); }

static tinynv_exec_t *ex;
static uint64_t qva = 0x50000;
static uint64_t submit_one(void) {
  launch(ex, qva += 0x1000);
  if (tinynv_exec_flush(ex)) { printf("  flush: %s\n", tinynv_last_error()); return 0; }
  trim();
  return ex->timeline;
}

static uint64_t target;
static int wait_rc = -2;
static void *waiter(void *arg) {
  (void)arg;
  pthread_mutex_lock(&mu);
  wait_rc = tinynv_exec_wait_yield(ex, target, 3.0);
  pthread_mutex_unlock(&mu);
  return NULL;
}

static void arm_yield(void) {
  ex = fresh();
  ex->unlock = u; ex->relock = l; ex->lock_arg = &mu;
  h_retire = 1;
  pthread_mutex_lock(&mu);
  target = submit_one();
  pthread_mutex_unlock(&mu);
  pthread_t t;
  pthread_create(&t, NULL, waiter, NULL);
  nap_us(20000);
  int got = lock_within(1.0);
  CHECK(got, "yield: another thread could not take the lock for 1 s while a wait polled (the wait holds it)");
  if (got) {
    CHECK(submit_one() > target, "yield: the other thread's launch was not handed over");
    pthread_mutex_unlock(&mu);
  }
  got = lock_within(1.0);
  if (got) { h_retire_now(); pthread_mutex_unlock(&mu); }
  pthread_join(t, NULL);
  CHECK(wait_rc == 0, "yield: the wait did not end with the release (rc %d: %s)", wait_rc, tinynv_last_error());
  h_retire_now();
}


static int idle_rc = -2;
static void *idler(void *arg) { (void)arg; pthread_mutex_lock(&mu); idle_rc = tinynv_exec_idle_yield(ex); pthread_mutex_unlock(&mu); return NULL; }
static void arm_needswait(void) {
  ex = fresh();
  ex->unlock = u; ex->relock = l; ex->lock_arg = &mu;
  h_retire = 1;
  pthread_mutex_lock(&mu);
  uint64_t t0 = submit_one();
  pthread_mutex_unlock(&mu);
  pthread_t a;
  pthread_create(&a, NULL, idler, NULL);
  nap_us(50000);
  int got = lock_within(1.0);
  CHECK(got, "needswait: could not take the lock while A's sync polled");
  uint64_t t1 = 0;
  if (got) { t1 = submit_one(); pthread_mutex_unlock(&mu); }
  nap_us(50000);
  pthread_mutex_lock(&h_mu); h_land(0, t0); pthread_mutex_unlock(&h_mu);
  pthread_join(a, NULL);
  pthread_mutex_lock(&mu);
  CHECK(idle_rc == 0, "needswait: A's sync failed: %s", tinynv_last_error());
  CHECK(t1 > t0 && tinynv_exec_needs_wait(ex), "needswait: B's launch (%llu) is outstanding and needs_wait says 0",
        (unsigned long long)t1);
  pthread_mutex_unlock(&mu);
  h_retire_now();
}

#define THREADS 4
#define ROUNDS 150
static atomic_int stop, bad;
static void *retirer(void *arg) {
  (void)arg;
  while (!atomic_load(&stop)) { pthread_mutex_lock(&mu); h_retire_now(); pthread_mutex_unlock(&mu); nap_us(200); }
  return NULL;
}
static void *worker(void *arg) {
  (void)arg;
  for (int i = 0; i < ROUNDS; i++) {
    pthread_mutex_lock(&mu);
    uint64_t v = submit_one();
    int rc = v ? tinynv_exec_wait_yield(ex, v, 3.0) : -1;
    if (!rc && (i & 7) == 0) rc = tinynv_exec_idle_yield(ex);
    pthread_mutex_unlock(&mu);
    if (rc) { atomic_fetch_add(&bad, 1); return NULL; }
  }
  return NULL;
}
static void arm_stress(void) {
  ex = fresh();
  ex->unlock = u; ex->relock = l; ex->lock_arg = &mu;
  h_retire = 1;
  pthread_t r, w[THREADS];
  atomic_store(&stop, 0);
  pthread_create(&r, NULL, retirer, NULL);
  for (int i = 0; i < THREADS; i++) pthread_create(&w[i], NULL, worker, NULL);
  for (int i = 0; i < THREADS; i++) pthread_join(w[i], NULL);
  atomic_store(&stop, 1);
  pthread_join(r, NULL);
  CHECK(!atomic_load(&bad), "stress: %d threads' waits failed: %s", atomic_load(&bad), tinynv_last_error());
  CHECK(!ex->waiters && !ex->poisoned, "stress: %d waiters left, poisoned %d", ex->waiters, ex->poisoned);
}

int main(int argc, char **argv) {
  const char *only = argc > 1 ? argv[1] : NULL;
  if (!only || !strcmp(only, "yield")) arm_yield();
  if (!only || !strcmp(only, "stress")) arm_stress();
  if (!only || !strcmp(only, "needswait")) arm_needswait();
  printf(fails ? "%d of %d checks failed\n" : "exec threads: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
