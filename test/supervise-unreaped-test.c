// Drive the real supervisor decisions with synthetic children: no socket, signal to another process, or external helper.
#include <spawn.h>
#include <poll.h>
#include <signal.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <time.h>
int test_kevent(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
pid_t test_waitpid(pid_t, int *, int);
int test_kill(pid_t, int);
int test_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *, const posix_spawnattr_t *, char *const [], char *const []);
int test_clock_gettime(clockid_t, struct timespec *);
#define main supervise_program_main
#define kevent(...) test_kevent(__VA_ARGS__)
#define waitpid(...) test_waitpid(__VA_ARGS__)
#define kill(...) test_kill(__VA_ARGS__)
#define posix_spawn(...) test_spawn(__VA_ARGS__)
#define clock_gettime(...) test_clock_gettime(__VA_ARGS__)
#include "../icudad/supervise.c"
#undef main
#undef kevent
#undef waitpid
#undef kill
#undef posix_spawn
#undef clock_gettime

#define CHILD_PID 123451
#define CLEAR_PID 123452
static int scenario, spawns, child_event, clear_event, saw_kill, saw_blocking_wait;
static uint64_t fake_ms;
int test_clock_gettime(clockid_t id, struct timespec *ts) {
  if (scenario != 6) return clock_gettime(id, ts);
  fake_ms += 600000; // advance past even the default clear helper's hard bound
  ts->tv_sec = (time_t)(fake_ms / 1000);
  ts->tv_nsec = (long)(fake_ms % 1000) * 1000000L;
  return 0;
}
int test_kill(pid_t pid, int sig) {
  if (sig == SIGKILL && ((scenario == 5 && pid == CHILD_PID) || (scenario == 6 && pid == CLEAR_PID))) saw_kill = 1;
  return 0;
}
int test_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr,
               char *const argv[], char *const env[]) {
  (void)path; (void)fa; (void)attr; (void)argv; (void)env;
  *pid = ++spawns == 1 ? CHILD_PID : CLEAR_PID;
  return 0;
}
pid_t test_waitpid(pid_t pid, int *st, int options) {
  if (pid == CHILD_PID) {
    if (scenario == 5) {
      if (options & WNOHANG) return 0;
      saw_blocking_wait = saw_kill; errno = ECHILD; return -1;
    }
    if (scenario == 0 || scenario == 1 || scenario == 4) return 0;
    if (scenario == 3) { errno = ECHILD; return -1; }
    *st = 1 << 8;
    return pid;
  }
  if (pid == CLEAR_PID) {
    if (scenario == 6) {
      if (options & WNOHANG) return 0;
      saw_blocking_wait = saw_kill; errno = ECHILD; return -1;
    }
    if (scenario == 2 || scenario == 4) return 0;
    *st = scenario == 1 ? 7 << 8 : 0;
    return pid;
  }
  errno = ECHILD;
  return -1;
}
int test_kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents,
                const struct timespec *timeout) {
  (void)kq; (void)nevents;
  if (changes && nchanges) return 0;
  if (scenario == 5 && spawns == 1) {
    if (!child_event++) { EV_SET(events, SIGTERM, EVFILT_SIGNAL, 0, 0, 0, NULL); return 1; }
    if (timeout) nanosleep(timeout, NULL);
    return 0;
  }
  int *emitted = spawns == 1 ? &child_event : &clear_event;
  if (!(*emitted)++) {
    EV_SET(events, spawns == 1 ? CHILD_PID : CLEAR_PID, EVFILT_PROC, 0, NOTE_EXIT, 0, NULL);
    return 1;
  }
  if (timeout) nanosleep(timeout, NULL); else usleep(10000);
  return 0;
}
static int run(int which, const char *expected) {
  int pp[2];
  if (pipe(pp)) return 0;
  pid_t pid = fork();
  if (pid < 0) { close(pp[0]); close(pp[1]); return 0; }
  if (!pid) {
    close(pp[0]); dup2(pp[1], STDERR_FILENO); close(pp[1]);
    scenario = which; spawns = child_event = clear_event = saw_kill = saw_blocking_wait = 0; fake_ms = 0;
    char *argv[] = {"icuda-supervise", "--bmclear", "/usr/bin/true", "--sock", "/tmp/icuda-q5-synthetic.sock",
                    "--no-clear-first", "--grace-s", "1", "--", "/usr/bin/true", NULL};
    int rc = supervise_program_main(10, argv);
    _exit(rc == 3 && spawns == 2 && (which < 5 || (saw_kill && saw_blocking_wait)) ? 0 : 1);
  }
  close(pp[1]);
  char buf[8192]; size_t used = 0; ssize_t n;
  while (used < sizeof(buf) - 1) {
    struct pollfd p = {.fd = pp[0], .events = POLLIN | POLLHUP};
    if (poll(&p, 1, 5000) <= 0) {
      kill(pid, SIGKILL); waitpid(pid, NULL, 0); close(pp[0]); return 0; // this test's child only
    }
    n = read(pp[0], buf + used, sizeof(buf) - 1 - used);
    if (n <= 0) break;
    used += (size_t)n;
  }
  buf[used] = 0; close(pp[0]);
  int st = 0;
  return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 && strstr(buf, expected);
}
int main(void) {
  int a = run(0, "unreaped child; clear verified");
  int b = run(1, "unreaped child; clear NOT verified");
  int c = run(2, "clear child could not be reaped: bus master NOT confirmed off");
  int d = run(3, "unreaped child; clear verified");
  int e = run(4, "unreaped child; clear NOT verified");
  int f = run(5, "unreaped child; clear verified");
  int g = run(6, "clear child could not be reaped: bus master NOT confirmed off");
  if (!a) puts("FAIL: unreaped child must run a verified clear and exit 3");
  if (!b) puts("FAIL: unreaped child with failed clear must report failure and exit 3");
  if (!c) puts("FAIL: unreapable clear helper must not be reported as verified");
  if (!d) puts("FAIL: waitpid failure must still attempt a clear and exit 3");
  if (!e) puts("FAIL: unreaped child and helper must not be reported as a verified clear");
  if (!f) puts("FAIL: failed reap after stop-grace SIGKILL must clear and exit 3");
  if (!g) puts("FAIL: failed reap after clear-helper SIGKILL must not be verified");
  printf("supervise-unreaped-test: 7 checks run, %d failed\n", !a + !b + !c + !d + !e + !f + !g);
  return !a || !b || !c || !d || !e || !f || !g;
}
