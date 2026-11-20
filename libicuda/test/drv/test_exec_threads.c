// Written for module D (D-M6, D-H9): the exec under several threads, the way tinynv.c drives it - every call under one
// lock (g_lock there, `mu` here) - built with ThreadSanitizer by `make test-tsan`.
//
//   yield    a synchronising wait (tinynv_exec_wait_yield) gives the lock up while it polls: another thread's launch and
//            flush get the lock within a second while the wait is outstanding, and the engine's release (landed here
//            under the lock, as a thread would see it) ends the wait. Before D-M6 the waiter held the lock for the whole
//            wait, so the other thread could not get in and the release never came: the wait timed out.
//   stress   four threads launch, flush and wait on the shared exec while a fifth lands the engine's releases; every
//            wait must end, and TSan must report nothing.
//   (the public API's half, on the null device, is test_null_threads.c: it cannot link against these stand-ins)
//
// PRE-REGISTERED: with the yield removed (timeline.c's `may_yield` forced to 0, the state before D-M6), `yield` fails:
// the other thread cannot take the lock for 1 s and the wait times out. Recorded in the commit that adds this test.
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
// what the harness keeps per submission is only needed until the submission's values are owed: dropped after each flush
// so a long run does not overflow its tables
static void trim(void) { pthread_mutex_lock(&h_mu); nev = 0; nplaced = 0; pthread_mutex_unlock(&h_mu); }

static tinynv_exec_t *ex;
static uint64_t qva = 0x50000;
static uint64_t submit_one(void) {   // with mu held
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
  nap_us(20000);   // the waiter is polling by now
  int got = lock_within(1.0);
  CHECK(got, "yield: another thread could not take the lock for 1 s while a wait polled (the wait holds it)");
  if (got) {
    CHECK(submit_one() > target, "yield: the other thread's launch was not handed over");
    pthread_mutex_unlock(&mu);
  }
  got = lock_within(1.0);   // the engine catches up; its release is seen under the lock, as the waiter reads it
  if (got) { h_retire_now(); pthread_mutex_unlock(&mu); }
  pthread_join(t, NULL);
  CHECK(wait_rc == 0, "yield: the wait did not end with the release (rc %d: %s)", wait_rc, tinynv_last_error());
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
  printf(fails ? "%d of %d checks failed\n" : "exec threads: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
