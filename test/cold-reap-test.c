
#include "../common/tg_conn.h"
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <stdint.h>
pid_t cold_test_waitpid(pid_t, int *, int);
int cold_test_kill(pid_t, int);
int cold_test_shutdown(int, int);
int cold_test_socketpair(int, int, int, int [2]);
int cold_test_nanosleep(const struct timespec *, struct timespec *);
uint64_t cold_test_now(void);
uint64_t cold_test_deadline(uint64_t);
#define main icudad_program_main
#define waitpid(...) cold_test_waitpid(__VA_ARGS__)
#define kill(...) cold_test_kill(__VA_ARGS__)
#define shutdown(...) cold_test_shutdown(__VA_ARGS__)
#define socketpair(...) cold_test_socketpair(__VA_ARGS__)
#define nanosleep(...) cold_test_nanosleep(__VA_ARGS__)
#define tg_now_ns(...) cold_test_now(__VA_ARGS__)
#define tg_deadline_ms(...) cold_test_deadline(__VA_ARGS__)
#include "../icudad/icudad.c"
#undef main
#undef waitpid
#undef kill
#undef shutdown
#undef socketpair
#undef nanosleep
#undef tg_now_ns
#undef tg_deadline_ms

static int mode, wait_calls, killed, shut, socketpair_calls;
static uint64_t clock_ns;
pid_t cold_test_waitpid(pid_t pid, int *st, int opts) {
  wait_calls++;
  if (mode == 2) { errno = ECHILD; return -1; }
  if (mode == 3) { errno = EINVAL; return -1; }
  if (mode == 1 && wait_calls >= 2) { if (st) *st = SIGKILL; return pid; }
  if (!(opts & WNOHANG)) { errno = EINVAL; return -1; }
  return 0;
}
int cold_test_kill(pid_t pid, int sig) { killed = pid == 123451 && sig == SIGKILL; return 0; }
int cold_test_shutdown(int fd, int how) { shut = fd == 123 && how == SHUT_RDWR; return 0; }
int cold_test_socketpair(int a, int b, int c, int fd[2]) { (void)a; (void)b; (void)c; (void)fd; socketpair_calls++; errno = EINVAL; return -1; }
int cold_test_nanosleep(const struct timespec *a, struct timespec *b) { (void)a; (void)b; return 0; }
uint64_t cold_test_now(void) { clock_ns += 600000000ull; return clock_ns; }
uint64_t cold_test_deadline(uint64_t ms) { return clock_ns + ms * 1000000ull; }
int main(void) {
  int checks = 0, failed = 0;
#define CHECK(x, msg) do { checks++; if (!(x)) { failed++; puts("FAIL: " msg); } } while (0)
  struct cold_watch w = {.pid=123451, .fd=123};
  mode = 0; clock_ns = 0; wait_calls = killed = shut = 0;
  kill_cold(&w);
  CHECK(killed && shut && w.killed, "timeout kills only the synthetic child and closes its channel");
  CHECK(w.unreaped && !w.reaped && wait_calls > 1, "unreapable child is bounded and recorded");
  w = (struct cold_watch){.pid=123451, .fd=123};
  mode = 1; clock_ns = 0; wait_calls = killed = shut = 0;
  kill_cold(&w);
  CHECK(w.reaped && !w.unreaped && WIFSIGNALED(w.status), "killed child is reaped when waitpid succeeds");
  w = (struct cold_watch){.pid=123451, .fd=123};
  mode = 2; clock_ns = 0; wait_calls = killed = shut = 0;
  watch_cold(&w);
  CHECK(!killed && shut && !w.reaped, "ECHILD does not signal a pid no longer known to be ours");
  w = (struct cold_watch){.pid=123451, .fd=123};
  mode = 3; clock_ns = 0; wait_calls = killed = shut = 0;
  watch_cold(&w);
  CHECK(!killed && shut && w.unreaped, "other waitpid errors retain the unreaped child without signaling");
  atomic_store(&g_cold_unreaped, -123451);
  cold_reaper((void *)(intptr_t)123451);
  CHECK(atomic_load(&g_cold_unreaped) == 123451, "reaper errors other than ECHILD keep the pid for later polling");
  mode = 2;
  atomic_store(&g_cold_unreaped, -123451);
  cold_reaper((void *)(intptr_t)123451);
  CHECK(atomic_load(&g_cold_unreaped) == 0, "ECHILD releases the deferred reaper guard");
  g_dirty = 1;
  atomic_store(&g_cold_unreaped, -123451);
  wait_calls = socketpair_calls = 0;
  int rc = cold_after_client();
  CHECK(atomic_load(&g_cold_unreaped) == -123451 && wait_calls == 0 && socketpair_calls == 0, "while the reaper owns waitpid no new helper starts");
  CHECK(rc != 0 && g_dirty, "an unreaped helper leaves the card not confirmed cold");
  atomic_store(&g_cold_unreaped, 0);
  socketpair_calls = 0;
  rc = cold_after_client();
  CHECK(socketpair_calls == 1 && rc != 0 && g_dirty, "a helper without its socketpair leaves the card not confirmed cold");
  printf("cold-reap-test: %d checks run, %d failed\n", checks, failed);
  return failed != 0;
}
