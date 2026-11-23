// Deterministic NOTE_EXIT-before-reap simulation; no sockets or real child processes in the simulated wait.
#include <sys/event.h>
#include <sys/wait.h>
int test_kevent(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
pid_t test_waitpid(pid_t, int *, int);
int test_kill(pid_t, int);
#define main supervise_program_main
#define kevent(...) test_kevent(__VA_ARGS__)
#define waitpid(...) test_waitpid(__VA_ARGS__)
#define kill(...) test_kill(__VA_ARGS__)
#include "../icudad/supervise.c"
#undef main
#undef kevent
#undef waitpid
#undef kill

static int calls, never_reap, emitted, with_signal;
int test_kill(pid_t pid, int sig) { (void)pid; (void)sig; return 0; }
pid_t test_waitpid(pid_t pid, int *st, int options) {
  (void)options;
  calls++;
  if (!never_reap && calls >= 3) { *st = 1 << 8; return pid; }
  return 0;
}
int test_kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents,
                const struct timespec *timeout) {
  (void)kq; (void)changes; (void)nchanges; (void)nevents;
  if (!emitted++) {
    EV_SET(events, 123456, EVFILT_PROC, 0, NOTE_EXIT, 0, NULL);
    if (with_signal) { EV_SET(events + 1, SIGTERM, EVFILT_SIGNAL, 0, 0, 0, NULL); return 2; }
    return 1;
  }
  if (!timeout) { pause(); return -1; } // old code sleeps indefinitely after consuming the one-shot event
  nanosleep(timeout, NULL);
  return 0;
}
static int run(int mode) {
  pid_t child = fork();
  if (child == 0) {
    alarm(3);
    calls = emitted = 0; never_reap = mode == 1; with_signal = mode == 2;
    int st = 0, sig = 0;
    int r = wait_child(123456, 0, with_signal, 0, &sig, &st);
    if (mode == 2 && r == 2) r = wait_child(123456, 0, 1, 0, &sig, &st);
    _exit(mode == 1 ? (r == 3 ? 0 : 1) : (r == 1 && WIFEXITED(st) && WEXITSTATUS(st) == 1 ? 0 : 1));
  }
  int status = 0;
  return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
int main(void) {
  int a = run(0), b = run(1), c = run(2);
  if (!a) puts("FAIL: early NOTE_EXIT must poll until the child is reaped");
  if (!b) puts("FAIL: an unreapable exit must return a bounded failure");
  if (!c) puts("FAIL: a simultaneous stop must preserve the pending reap");
  printf("supervise-wait-test: 3 checks run, %d failed\n", !a + !b + !c);
  return !a || !b || !c;
}
