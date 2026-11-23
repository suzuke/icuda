// icuda-supervise: the parent launchd keeps alive (launchd/, phase 1). It starts icudad, waits on it, and the moment
// icudad is gone by anything but its own verified exit 0, it runs the one-shot bus-master clear (icuda-bmclear) on the
// server's socket, then exits so that launchd starts the pair again.
//
//   icuda-supervise --bmclear PATH (--sock PATH | --real) [--grace-s N] [--clear-deadline-ms N] [--no-clear-first]
//                   [--server APP --snapshot-dir DIR [--server-wait-ms N]] -- ICUDAD [ICUDAD ARGS...]
// Optional server ownership is implemented in server_owner.inc and documented in launchd/README.md.
//
// WHY A PARENT AND NOT launchd ALONE. launchd has no "run this when the job exits abnormally" hook (launchd.plist(5):
// KeepAlive only restarts, throttled to once every ThrottleInterval, 10 s by default). The clear must come at once:
// when icudad dies its upstream closes, server.c ends the session and the dext's Stop_Impl completes every DMA mapping
// with bus mastering still on (TinyGPUDriverUserClient.cpp:78-97), and macuda saw DART faults 52 ms after a server's
// session ended under a decoding card, a panic within about 30 s. A restarted icudad clearing at its start would come
// 10 s late at best, and never if it fails to start. This parent is already waiting: kevent(EVFILT_PROC, NOTE_EXIT)
// wakes it, and the clear is spawned before anything else is done.
//
// WHAT IT IS, kept small: one thread, no socket of its own (the clear's connection is the clear's), no signal handler
// (signals are read from a kqueue, EVFILT_SIGNAL, with their delivery ignored), nothing in its descriptors reaches its
// children (POSIX_SPAWN_CLOEXEC_DEFAULT; stdin /dev/null, stdout and stderr shared, which launchd points at the log).
// In the default mode it never starts a server. The opt-in mode additionally owns and signals its own server child.
//
// THE STEPS
//   1 the socket: --sock PATH, or --real (${DARWIN_USER_TEMP_DIR}tinygpu.sock from confstr, what launchd uses: launchd's
//     environment cannot move it). If it is the real server's socket, ICUDA_BMCLEAR_REAL_OK=1 must be set (the clear's
//     own opt-in, which the clear checks again), else exit 2 before anything runs: a supervisor that could not clear
//     after a crash must not start icudad. icudad's argv must not carry --upstream: the supervisor appends
//     "--upstream SOCK" itself, so icudad and the clear can never be pointed at two different servers.
//   2 clear first (unless --no-clear-first): the clear must verify before icudad starts. It covers a
//     supervisor that was itself killed with icudad (launchd's SIGKILL of the job's process group after ExitTimeOut, a
//     user's kill -9), which left nobody to clear; and the dext turns bus mastering on at its own start
//     (TinyGPUDriver.cpp:57-60). If a stop arrives during this clear, exit 0 only when the clear verified; otherwise 3.
//   3 icudad: posix_spawn, default signal actions, an empty mask, the same process group and stdio as the supervisor's.
//     It watches its parent; if the supervisor exits, it stops serving and clears its own still-open session.
//   4 a stop (SIGTERM, SIGINT, SIGHUP, SIGQUIT and the other catchable signals icudad itself treats as a stop) is passed
//     on to icudad as the same signal; icudad then clears, reads back and exits 0, or stays WEDGED retrying. THE STOP
//     GRACE: --grace-s after the first stop (default 100), if icudad still runs, the supervisor SIGKILLs it and runs the
//     clear. That is the operator's choice (b) in icudad's header (kill, then the one-shot clear at once, accepting the
//     window between the two), made automatically, because the alternative is worse: launchd's own SIGKILL after
//     ExitTimeOut takes the whole process group, icudad and this supervisor, and then nobody clears at all. So the
//     grace plus the clear's hard bound must end before ExitTimeOut: the plist sets ExitTimeOut 150, with grace 100 and
//     the clear's 20 s deadline (34.5 s hard bound, below), and test/install-test.sh checks that sum on the plist the
//     installer writes. The grace is above icudad's own worst stop with its default deadlines (75 s, icudad.c header).
//   5 icudad gone. Exit 0 is icudad's own verified clear (it exits 0 only after reading bit 2 back clear, or in
//     --readonly, which maps no DMA): nothing to do, exit 0, and launchd (KeepAlive SuccessfulExit=false) leaves it
//     stopped. ANYTHING ELSE runs the clear at once, before the log line: a signal (SIGKILL, SIGSEGV, SIGABRT, ...), exit
//     1 (the server ended the session, or a failed start: harmless to clear after), exit 2 (refused to start:
//     harmless too). If the child cannot be reaped, attempt the bounded clear and exit 3 regardless of the result.
//     Fail-safe: one rule, no list of exit codes to keep in step with icudad.
//   6 the clear is waited on up to its hard bound (the deadline + 2 x 5 s calls + 3 s, plus 1.5 s); past that it is
//     SIGKILLed (it never got that far in any test: it has an alarm of its own). Signals meanwhile are noted, not
//     passed on: there is nobody left to pass them to, and the clear is the one thing that must finish.
//
// EXIT STATUS: 0 icudad exited 0 (its own verified clear); 1 icudad ended otherwise, and the clear read bus mastering
// back off; 3 a clear did NOT confirm it off, or the icudad child could not be reaped (even if the clear verified);
// 2 usage or a refused setup (nothing started); 4 icudad could not be started (the clear first still ran).
// Every exit but 0 makes launchd start the pair again after ThrottleInterval.
#include "../common/tg.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {   // one write per line, with the time: launchd's log has none of its own
  char line[2048], ts[32];
  struct timespec rt;
  clock_gettime(CLOCK_REALTIME, &rt);   // milliseconds: a kill-to-clear order against kernel DART lines needs them
  time_t now = rt.tv_sec;
  struct tm tm;
  strftime(ts, sizeof(ts), "%F %T", localtime_r(&now, &tm));
  int h = snprintf(line, sizeof(line), "%s.%03ld icuda-supervise[%d]: ", ts, rt.tv_nsec / 1000000L, (int)getpid());
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line + h, sizeof(line) - (size_t)h - 1, fmt, ap);
  va_end(ap);
  size_t len = (size_t)h + (n < 0 ? 0 : (size_t)n < sizeof(line) - (size_t)h - 1 ? (size_t)n : sizeof(line) - (size_t)h - 2);
  line[len++] = '\n';
  (void)!write(2, line, len);
}
static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static void usage(void) {
  fprintf(stderr, "usage: icuda-supervise --bmclear PATH (--sock PATH | --real) [--grace-s N] [--clear-deadline-ms N] [--no-clear-first]\n"
                  "                       [--server APP --snapshot-dir DIR [--server-wait-ms N]]\n"
                  "                       -- ICUDAD [ICUDAD ARGS...]   (no --upstream: the supervisor adds it)\n"
                  "  exit: 0 icudad's own clear; 1 icudad died and the clear verified; 3 clear unverified or child unreaped;\n"
                  "        2 usage or refused setup; 4 icudad could not be started\n");
  exit(2);
}
static unsigned long arg_num(const char *name, const char *v, unsigned long lo, unsigned long hi) {
  char *end;
  errno = 0;
  unsigned long long x = strtoull(v, &end, 10);
  if (errno || !*v || *end || x < lo || x > hi) {
    fprintf(stderr, "icuda-supervise: %s %s: want a whole number from %lu to %lu\n", name, v, lo, hi);
    exit(2);
  }
  return (unsigned long)x;
}

// the signals icudad treats as a stop (icudad.c TERM_SIGS), which the supervisor passes on; SIGTRAP and SIGSYS are left
// out (from another process they are a stop for icudad too, but launchd never sends them)
static const int STOP_SIGS[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGALRM, SIGUSR1, SIGUSR2, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGEMT};
#define NSTOP ((int)(sizeof(STOP_SIGS) / sizeof(STOP_SIGS[0])))
static const char *sname(int s) {
  switch (s) {
  case SIGHUP: return "SIGHUP";
  case SIGINT: return "SIGINT";
  case SIGQUIT: return "SIGQUIT";
  case SIGILL: return "SIGILL";
  case SIGTRAP: return "SIGTRAP";
  case SIGABRT: return "SIGABRT";
  case SIGEMT: return "SIGEMT";
  case SIGFPE: return "SIGFPE";
  case SIGKILL: return "SIGKILL";
  case SIGBUS: return "SIGBUS";
  case SIGSEGV: return "SIGSEGV";
  case SIGSYS: return "SIGSYS";
  case SIGPIPE: return "SIGPIPE";
  case SIGALRM: return "SIGALRM";
  case SIGTERM: return "SIGTERM";
  case SIGXCPU: return "SIGXCPU";
  case SIGXFSZ: return "SIGXFSZ";
  case SIGVTALRM: return "SIGVTALRM";
  case SIGPROF: return "SIGPROF";
  case SIGUSR1: return "SIGUSR1";
  case SIGUSR2: return "SIGUSR2";
  default: return "a signal";
  }
}

static int g_kq = -1;
static const char *g_bmclear, *g_sock;
static unsigned long g_clear_deadline_ms = 20000;

// spawn argv with default signal actions, an empty mask, stdin /dev/null, nothing else inherited but stdout/stderr
static int spawn(pid_t *pid, char *const argv[]) {
  posix_spawnattr_t at;
  posix_spawn_file_actions_t fa;
  sigset_t all, none;
  sigfillset(&all);
  sigdelset(&all, SIGKILL);
  sigdelset(&all, SIGSTOP);
  sigemptyset(&none);
  posix_spawnattr_init(&at);
  posix_spawnattr_setsigdefault(&at, &all);
  posix_spawnattr_setsigmask(&at, &none);
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT);
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addinherit_np(&fa, 1);
  posix_spawn_file_actions_addinherit_np(&fa, 2);
  int rc = posix_spawn(pid, argv[0], &fa, &at, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  return rc;
}
// A failed registration does not prove the child exited. Fall back to bounded waitpid polling while still handling signals.
static int watch_exit(pid_t pid) {
  struct kevent ch;
  EV_SET(&ch, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
  if (kevent(g_kq, &ch, 1, NULL, 0, NULL) == 0) return 0;
  if (errno != ESRCH) say("cannot watch pid %d exit (%s); polling waitpid", (int)pid, strerror(errno));
  return 1;
}
static void describe(int st, char *out, size_t n) {
  if (WIFEXITED(st)) snprintf(out, n, "exited %d", WEXITSTATUS(st));
  else if (WIFSIGNALED(st)) snprintf(out, n, "died of %s (signal %d)%s", sname(WTERMSIG(st)), WTERMSIG(st), WCOREDUMP(st) ? ", core dumped" : "");
  else snprintf(out, n, "ended (status %#x)", st);
}
// wait for pid on the kqueue until deadline_ms (0: no deadline). A stop signal that arrives is recorded in *sig (the
// first one) and, with fwd, passed on to pid; with fwd the wait then returns 2, so the caller can start its grace.
// 1 exited (*st filled), 0 the deadline passed, 2 a stop came (fwd only), 3 exit could not be reaped safely.
static int g_stop_seen;   // a stop came while nothing could take it (the clear running)
#ifndef SUP_REAP_MS
#define SUP_REAP_MS 2000
#endif
static pid_t g_reap_pid;
static uint64_t g_reap_deadline;
static int wait_child(pid_t pid, uint64_t deadline_ms, int fwd, int poll_exit, int *sig, int *st) {
  if (g_reap_pid != pid) { g_reap_pid = pid; g_reap_deadline = 0; }
  for (;;) {
    pid_t w = waitpid(pid, st, WNOHANG);
    if (w == pid) { g_reap_deadline = 0; return 1; }
    if (w < 0 && errno != EINTR) { say("waitpid %d: %s; cannot confirm child reaped", (int)pid, strerror(errno)); return 3; }
    struct timespec ts, *tp = NULL;
    uint64_t now = now_ms();
    if (g_reap_deadline && now >= g_reap_deadline) {
      say("pid %d reported exit but could not be reaped within %d ms", (int)pid, SUP_REAP_MS);
      return 3;
    }
    if (deadline_ms) {
      if (now >= deadline_ms) return g_reap_deadline ? 3 : 0;
      uint64_t left = deadline_ms - now;
      ts.tv_sec = (time_t)(left / 1000);
      ts.tv_nsec = (long)(left % 1000) * 1000000L;
      tp = &ts;
    }
    if ((poll_exit || g_reap_deadline) && (!tp || ts.tv_sec || ts.tv_nsec > 100000000L)) {
      ts.tv_sec = 0;
      ts.tv_nsec = 100000000L;
      tp = &ts;
    }
    struct kevent ev[8];
    int k = kevent(g_kq, NULL, 0, ev, 8, tp), got = 0;
    if (k < 0 && errno != EINTR) { say("kevent: %s", strerror(errno)); usleep(100000); }
    for (int i = 0; i < k; i++) {
      if (ev[i].filter == EVFILT_PROC && ev[i].ident == (uintptr_t)pid && (ev[i].fflags & NOTE_EXIT)) {
        if (!g_reap_deadline) g_reap_deadline = now_ms() + SUP_REAP_MS;
        continue;
      }
      if (ev[i].filter != EVFILT_SIGNAL) continue;
      int s = (int)ev[i].ident;
      if (sig && !*sig) *sig = s;
      got = 1;
      if (fwd) {
        say("%s received: passed on to icudad (pid %d)", sname(s), (int)pid);
        kill(pid, s);
      } else {
        g_stop_seen = s;
        say("%s received while the clear runs: noted, not passed on (the clear finishes first)", sname(s));
      }
    }
    if (got && fwd) return 2;
  }
}

// THE CLEAR: icuda-bmclear on the socket, waited on to its hard bound. Its exit status (0: off and read back), or -1.
static int run_clear(const char *why, uint64_t t_seen) {
  char dl[32];
  snprintf(dl, sizeof(dl), "%lu", g_clear_deadline_ms);
  char *argv[] = {(char *)g_bmclear, "--sock", (char *)g_sock, "--deadline-ms", dl, NULL};
  uint64_t t0 = now_ms();
  pid_t pid;
  int rc = spawn(&pid, argv);
  if (rc) { say("CLEAR NOT RUN: %s could not be started (%s), after %s. Operator: run it by hand now: ICUDA_BMCLEAR_REAL_OK=1 \"%s\" --sock \"%s\"", g_bmclear, strerror(rc), why, g_bmclear, g_sock); return -1; }
  say("one-shot clear started (pid %d) %llu ms after observing %s: %s --sock %s --deadline-ms %s", (int)pid, (unsigned long long)(t0 - t_seen), why, g_bmclear,
      g_sock, dl);
  int poll_exit = watch_exit(pid);
  // the clear's own alarm: deadline + 2 x 5 s calls + 3 s (icudad/bmclear.c); 1.5 s more here
  uint64_t bound = t0 + g_clear_deadline_ms + 2 * 5000 + 3000 + 1500;
  int st = 0, sig = 0;
  int waited = wait_child(pid, bound, 0, poll_exit, &sig, &st);
  if (waited == 3) { say("clear child could not be reaped: bus master NOT confirmed off"); return -1; }
  if (!waited) {
    say("the clear (pid %d) still runs past its own hard bound: SIGKILL", (int)pid);
    kill(pid, SIGKILL);
    pid_t w;
    do w = waitpid(pid, &st, 0); while (w < 0 && errno == EINTR);
    if (w != pid) { say("clear child could not be reaped: bus master NOT confirmed off"); return -1; }
  }
  char d[96];
  describe(st, d, sizeof(d));
  int x = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  say("one-shot clear %s after %llu ms: %s", d, (unsigned long long)(now_ms() - t0),
      x == 0 ? "bus master read back OFF" : "bus master NOT confirmed off (see its line above)");
  if (x != 0)
    say("Operator: with the card in view, run ICUDA_BMCLEAR_REAL_OK=1 \"%s\" --sock \"%s\"; then run iCuda's tools/preflight.sh. "
        "See icudad/bmclear.c for exit statuses", g_bmclear, g_sock);
  return x;
}

// An exit notification without a reap cannot prove a clean exit. Attempt the bounded clear even if the old
// session is still live: the one-client server queues it, and the helper fails without writing if it is not served.
// Whether that attempt verifies the clear or not, preserve exit 3 so launchd and the operator see the uncertainty.
static int clear_unreaped(pid_t pid) {
  char why[128];
  snprintf(why, sizeof(why), "icudad (pid %d) could not be reaped", (int)pid);
  int rc = run_clear(why, now_ms());
  say("unreaped child; clear %s; exiting 3 (operator attention)", rc == 0 ? "verified" : "NOT verified");
  return 3;
}

#include "server_owner.inc"

int main(int argc, char **argv) {
  int real = 0, clear_first = 1, iarg = -1;
  unsigned long grace_s = 100;
  const char *server_app = NULL, *snapshot_dir = NULL;
  unsigned long server_wait_ms = 10000;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--")) { iarg = i + 1; break; }
    if (!strcmp(argv[i], "--real")) real = 1;
    else if (!strcmp(argv[i], "--no-clear-first")) clear_first = 0;
    else if (!strcmp(argv[i], "--server") && i + 1 < argc) server_app = argv[++i];
    else if (!strcmp(argv[i], "--snapshot-dir") && i + 1 < argc) snapshot_dir = argv[++i];
    else if (!strcmp(argv[i], "--server-wait-ms") && i + 1 < argc) server_wait_ms = arg_num("--server-wait-ms", argv[++i], 1, 60000);
    else if (!strcmp(argv[i], "--sock") && i + 1 < argc) g_sock = argv[++i];
    else if (!strcmp(argv[i], "--bmclear") && i + 1 < argc) g_bmclear = argv[++i];
    else if (!strcmp(argv[i], "--grace-s") && i + 1 < argc) grace_s = arg_num("--grace-s", argv[++i], 1, 3600);
    else if (!strcmp(argv[i], "--clear-deadline-ms") && i + 1 < argc) g_clear_deadline_ms = arg_num("--clear-deadline-ms", argv[++i], 1, 600000);
    else usage();
  }
  if (iarg < 0 || iarg >= argc || !g_bmclear || !*g_bmclear || real == (g_sock != NULL)) usage();
  for (int i = iarg; i < argc; i++) {
    if (!strcmp(argv[i], "--upstream")) { say("refusing: icudad's arguments carry --upstream; the supervisor adds it (one socket for icudad and the clear)"); return 2; }
    if (!strcmp(argv[i], "--supervisor-pid")) { say("refusing: icudad's arguments carry --supervisor-pid; the supervisor adds it"); return 2; }
  }
  if (getenv("ICUDAD_UPSTREAM")) { say("refusing: ICUDAD_UPSTREAM is set; the supervisor gives icudad its upstream"); return 2; }
  char rpath[1024];
  if (real) {
    if (tg_real_socket_path(rpath, sizeof(rpath))) { say("refusing: --real, but confstr(_CS_DARWIN_USER_TEMP_DIR) gives no directory"); return 2; }
    g_sock = rpath;
  }
  if (!*g_sock) usage();
  char owner_sock[PATH_MAX];
  if (server_app) {
    if (owner_canonical_socket(g_sock, owner_sock, sizeof(owner_sock)) || (!real && strcmp(g_sock, owner_sock))) {
      say("refusing: owned server socket path must be absolute and canonical, with an existing canonical parent"); return 2;
    }
    // --real is generated from confstr, whose /var spelling can be a symlink on macOS; give the server and lsof
    // the same canonical spelling while the existing real-socket checks still recognize it.
    g_sock = owner_sock;
  }
  if (server_app && (!clear_first || !snapshot_dir || snapshot_dir[0] != '/' || server_app[0] != '/' || access(server_app, X_OK))) {
    say("refusing: --server requires an executable absolute app, --snapshot-dir ABSOLUTE, and clear-first"); return 2;
  }
  if (!server_app && snapshot_dir) usage();
  if (server_app) {
    int confirm = 0;
    for (int i = iarg; i < argc; i++) if (!strcmp(argv[i], "--confirm-start")) confirm = 1;
    if (!confirm) { say("refusing: --server requires icudad --confirm-start"); return 2; }
  }
  if (access(g_bmclear, X_OK)) { say("refusing: the clear %s is not executable (%s): icudad is not started without it", g_bmclear, strerror(errno)); return 2; }
  if (access(argv[iarg], X_OK)) { say("refusing: icudad %s is not executable (%s)", argv[iarg], strerror(errno)); return 2; }
  int is_real = tg_is_real_socket(g_sock);
  if (is_real && !tg_real_bmclear_ok()) {
    say("refusing: %s is the real TinyGPU server's socket and %s=1 is not set: the clear after a crash would be refused, so icudad "
        "is not started", g_sock, TG_REAL_BMCLEAR_ENV);
    return 2;
  }
  // signals: delivery ignored (so none can end or interrupt this process), each one read from the kqueue
  signal(SIGPIPE, SIG_IGN);
  if ((g_kq = kqueue()) < 0) { say("kqueue: %s", strerror(errno)); return 2; }
  fcntl(g_kq, F_SETFD, FD_CLOEXEC);
  for (int k = 0; k < NSTOP; k++) {
    signal(STOP_SIGS[k], SIG_IGN);
    struct kevent ch;
    EV_SET(&ch, (uintptr_t)STOP_SIGS[k], EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    if (kevent(g_kq, &ch, 1, NULL, 0, NULL)) { say("kevent(EVFILT_SIGNAL): %s", strerror(errno)); return 2; }
  }
  say("supervising icudad on %s%s; the clear: %s; stop grace %lu s, clear deadline %lu ms", g_sock, is_real ? " (the real server's socket)" : "",
      g_bmclear, grace_s, g_clear_deadline_ms);

  if (server_app) {
    int n = argc - iarg;
    char **iv = calloc((size_t)n + 5, sizeof(*iv));
    if (!iv) return 2;
    for (int i = 0; i < n; i++) iv[i] = argv[iarg + i];
    char parent[32]; snprintf(parent, sizeof(parent), "%d", (int)getpid());
    iv[n] = "--upstream"; iv[n + 1] = (char *)g_sock;
    iv[n + 2] = "--supervisor-pid"; iv[n + 3] = parent;
    int result = owner_main(server_app, snapshot_dir, server_wait_ms, grace_s, iv);
    free(iv);
    return result;
  }

  if (clear_first) {
    say("clear first, before icudad starts (a supervisor killed with icudad left nobody to clear)");
    int first_clear = run_clear("the supervisor's start", now_ms());
    if (g_stop_seen) {
      if (first_clear != 0) { say("%s came before icudad started and the first clear did NOT confirm bus master off: exiting 3", sname(g_stop_seen)); return 3; }
      say("%s came before icudad started: not starting it; exiting 0 (a stop)", sname(g_stop_seen));
      return 0;
    }
    if (first_clear != 0) { say("first clear did NOT confirm bus master off: not starting icudad; exiting 3"); return 3; }
  }
  // icudad watches this exact parent and clears its own upstream if the supervisor disappears.
  int n = argc - iarg;
  char **iv = calloc((size_t)n + 5, sizeof(char *));
  if (!iv) { say("out of memory"); return 2; }
  for (int i = 0; i < n; i++) iv[i] = argv[iarg + i];
  iv[n] = "--upstream";
  iv[n + 1] = (char *)g_sock;
  char parent[32];
  snprintf(parent, sizeof(parent), "%d", (int)getpid());
  iv[n + 2] = "--supervisor-pid";
  iv[n + 3] = parent;
  pid_t ip;
  int rc = spawn(&ip, iv);
  if (rc) { say("icudad %s could not be started: %s", iv[0], strerror(rc)); return 4; }
  say("icudad started, pid %d", (int)ip);
  int poll_exit = watch_exit(ip);
  int st = 0, sig = 0, exited = 0;
  uint64_t t_stop = 0;
  while (!exited) {
    int r = wait_child(ip, t_stop ? t_stop + grace_s * 1000u : 0, 1, poll_exit, &sig, &st);
    if (r == 1) break;
    if (r == 3) return clear_unreaped(ip);
    if (r == 2) {
      if (!t_stop) { t_stop = now_ms(); say("first stop (%s): icudad has %lu s to clear and exit 0, then it is SIGKILLed and the one-shot clear runs", sname(sig), grace_s); }
      continue;
    }
    say("STOP GRACE OVER: icudad (pid %d) still runs %lu s after %s (WEDGED, or a stop slower than its deadlines). SIGKILL now, then the one-shot "
        "clear at once: the operator's choice (b) in icudad's header, taken because launchd's SIGKILL after ExitTimeOut would take this "
        "supervisor too and leave nobody to clear", (int)ip, grace_s, sname(sig));
    kill(ip, SIGKILL);
    pid_t w;
    do w = waitpid(ip, &st, 0); while (w < 0 && errno == EINTR);
    if (w != ip) return clear_unreaped(ip);
    break;
  }
  uint64_t t_gone = now_ms();
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
    say("icudad (pid %d) exited 0: its own verified clear (or --readonly); no one-shot clear needed", (int)ip);
    return 0;
  }
  char d[96], why[160];
  describe(st, d, sizeof(d));
  snprintf(why, sizeof(why), "icudad (pid %d) %s", (int)ip, d);
  int x = run_clear(why, t_gone);   // first, before anything else is logged
  say("%s; the one-shot clear %s", why, x == 0 ? "read bus master back off: exiting 1 (launchd starts the pair again)" : "did NOT confirm bus master off: exiting 3");
  return x == 0 ? 1 : 3;
}
