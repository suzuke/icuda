// Optional ownership of a TinyGPU server. Included by supervise.c so the original mode and its tests keep their helpers.
// See launchd/README.md for the cooperative lock, foreign-server limitation, restart limit and stop policy.
#include <libproc.h>
#include <limits.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <util.h>

#define OWNER_TICK_MS 100
#define OWNER_SERVER_STOP_MS 5000
#define OWNER_REAP_MS 2000
#define OWNER_RESTARTS 1

typedef struct {
  const char *app, *snapdir;
  unsigned long wait_ms, grace_s;
  int lockfd, sig, server_dead, server_unknown, server_status, helper_unreaped, snap_failed;
  pid_t server, daemon, snaps[8];
  unsigned nsnaps, deaths;
  dev_t sockdev;
  ino_t sockino;
  uint64_t next_scan;
} owner_t;

static void owner_kill_scanner(pid_t child) {
  (void)kill(child, SIGKILL);
  uint64_t end = now_ms() + OWNER_REAP_MS;
  while (now_ms() < end) {
    pid_t w = waitpid(child, NULL, WNOHANG);
    if (w == child || (w < 0 && errno != EINTR)) return;
    usleep(10000);
  }
  say("process scan child could not be reaped; refusing ownership");
}

static int owner_is_server(pid_t pid) {
#ifdef ICUDAD_OWNER_TEST
  const char *name = "FakeTinyGPU";
#else
  const char *name = "TinyGPU";
#endif
  char path[PROC_PIDPATHINFO_MAXSIZE];
  errno = 0;
  int len = proc_pidpath(pid, path, sizeof(path));
#ifdef ICUDAD_OWNER_TEST
  if (getenv("ICUDA_OWNER_TEST_EXE_UNKNOWN")) { len = 0; errno = EPERM; }
#endif
  if (len <= 0) return errno != ESRCH;
  const char *base = strrchr(path, '/');
  return !base || !strcasecmp(base + 1, name);
}

// pgrep searches the full command line card-wide, not merely this socket. The test-only executable searches a
// differently named stand-in and refuses real sockets; no production runtime switch can suppress the real check.
static int owner_servers(pid_t *only) {
#ifdef ICUDAD_OWNER_TEST
  const char *pat = "(^|/)FakeTinyGPU server([[:space:]]|$)";
#else
  const char *pat = "(^|/)TinyGPU server([[:space:]]|$)";
#endif
  int p[2];
  if (pipe(p)) return -1;
  pid_t child = fork();
  if (child < 0) { close(p[0]); close(p[1]); return -1; }
  if (!child) {
    close(p[0]); dup2(p[1], STDOUT_FILENO); close(p[1]);
    int n = open("/dev/null", O_WRONLY); if (n >= 0) { dup2(n, STDERR_FILENO); close(n); }
    execl("/usr/bin/pgrep", "pgrep", "-f", pat, (char *)NULL); _exit(127);
  }
  close(p[1]);
  if (fcntl(p[0], F_SETFL, O_NONBLOCK)) { close(p[0]); owner_kill_scanner(child); return -1; }
  char buf[8192]; size_t used = 0;
  uint64_t deadline = now_ms() + 2000;
  int eof = 0;
  while (used < sizeof(buf) - 1) {
    ssize_t n = read(p[0], buf + used, sizeof(buf) - 1 - used);
    if (n > 0) { used += (size_t)n; continue; }
    if (n < 0 && errno == EINTR) { if (now_ms() >= deadline) break; continue; }
    if (n == 0) { eof = 1; break; }
    if (errno != EAGAIN && errno != EWOULDBLOCK) break;
    if (now_ms() >= deadline) break;
    struct pollfd f = {.fd = p[0], .events = POLLIN};
    if (poll(&f, 1, 100) < 0 && errno != EINTR) break;
  }
  close(p[0]); buf[used] = 0;
  int st = 0; pid_t w = 0;
  while (now_ms() < deadline) {
    w = waitpid(child, &st, WNOHANG);
    if (w == child || (w < 0 && errno != EINTR)) break;
    usleep(10000);
  }
  if (w == 0 || (w < 0 && errno == EINTR)) {
    owner_kill_scanner(child);
    return -1;
  }
  if (!eof || w != child || !WIFEXITED(st) || (WEXITSTATUS(st) != 0 && WEXITSTATUS(st) != 1) || used == sizeof(buf) - 1) return -1;
  int count = 0; char *save = NULL;
  for (char *s = strtok_r(buf, "\n", &save); s; s = strtok_r(NULL, "\n", &save)) {
    char *end; long v = strtol(s, &end, 10);
    if (*end || v <= 0 || v > INT_MAX) return -1;
    if (!owner_is_server((pid_t)v)) continue;
    if (only) *only = (pid_t)v;
    count++;
  }
  return count;
}

static int owner_lock(owner_t *o) {
  char dir[PATH_MAX], path[PATH_MAX];
#ifdef ICUDAD_OWNER_TEST
  const char *test = getenv("ICUDA_OWNER_TEST_LOCK");
  if (!test || test[0] != '/' || tg_is_real_socket(g_sock)) return -1;
  if (snprintf(path, sizeof(path), "%s", test) >= (int)sizeof(path)) return -1;
#else
  if (!confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir))) return -1;
  if (snprintf(path, sizeof(path), "%sicuda-tinygpu-server.lock", dir) >= (int)sizeof(path)) return -1;
#endif
  (void)dir;
  o->lockfd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (o->lockfd < 0) return -1;
  struct stat st;
  if (fstat(o->lockfd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() || flock(o->lockfd, LOCK_EX | LOCK_NB)) return -1;
  return 0;
}

// Resolve the existing parent because the socket itself usually does not exist yet. Existing paths are also
// resolved in full to reject a final-component symlink. lsof matches the exact bound name, not the inode.
static int owner_canonical_socket(const char *path, char *out, size_t outsz) {
  char parent[PATH_MAX], resolved[PATH_MAX], full[PATH_MAX];
  const char *slash = strrchr(path, '/');
  if (path[0] != '/' || !slash || !slash[1] || !strcmp(slash + 1, ".") || !strcmp(slash + 1, "..")) return -1;
  size_t n = (size_t)(slash - path);
  if (n >= sizeof(parent)) return -1;
  if (!n) strcpy(parent, "/"); else { memcpy(parent, path, n); parent[n] = 0; }
  if (!realpath(parent, resolved)) return -1;
  if (snprintf(full, sizeof(full), "%s%s%s", resolved, !strcmp(resolved, "/") ? "" : "/", slash + 1) >= (int)sizeof(full)) return -1;
  struct stat st;
  if (!lstat(path, &st)) {
    char actual[PATH_MAX];
    if (!realpath(path, actual) || strcmp(actual, full)) return -1;
  } else if (errno != ENOENT) return -1;
  if (snprintf(out, outsz, "%s", full) >= (int)outsz) return -1;
  return 0;
}

// Start the PTY reader before the server exists. It owns a new session and keeps only the PTY and log
// descriptors; in particular it must not hold the ownership flock. The parent keeps the slave open during
// the handshake, so the logger cannot mistake startup for the end of the server. A failed setup starts no server.
static int owner_logger_start(int master) {
#ifdef ICUDAD_OWNER_TEST
  if (getenv("ICUDA_OWNER_TEST_LOGGER_FAIL")) return -1;
#endif
  int ready[2]; if (pipe(ready)) return -1;
  pid_t stage = fork();
  if (stage < 0) { close(ready[0]); close(ready[1]); return -1; }
  if (!stage) {
    close(ready[0]);
    if (setsid() < 0) _exit(1);
    pid_t logger = fork();
    if (logger < 0) _exit(1);
    if (logger) _exit(0);
    int m = fcntl(master, F_DUPFD, 10), logfd = fcntl(STDERR_FILENO, F_DUPFD, 10), ack = fcntl(ready[1], F_DUPFD, 10);
    if (m < 0 || logfd < 0 || ack < 0 || dup2(m, 3) < 0 || dup2(logfd, 4) < 0 || dup2(ack, 5) < 0) _exit(1);
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0) limit = 65536;
    for (int fd = 6; fd < limit; fd++) close(fd);
    close(0); close(1); close(2);
    signal(SIGHUP, SIG_IGN); signal(SIGPIPE, SIG_IGN);
    dprintf(4, "owned-server PTY logger %d started\n", (int)getpid());
    if (write(5, "R", 1) != 1) _exit(1);
    close(5);
    for (;;) {
      char buf[4096]; ssize_t n = read(3, buf, sizeof(buf));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      size_t off = 0;
      while (off < (size_t)n) {
        ssize_t w = write(4, buf + off, (size_t)n - off);
        if (w > 0) off += (size_t)w;
        else if (w < 0 && errno == EINTR) continue;
        else break; // Keep draining even if the log is unavailable: the server must not lose its PTY.
      }
    }
    dprintf(4, "owned-server PTY logger %d ended\n", (int)getpid());
    _exit(0);
  }
  close(ready[1]);
  uint64_t end = now_ms() + 2000; int st = 0; pid_t w = 0;
  while (now_ms() < end) {
    w = waitpid(stage, &st, WNOHANG);
    if (w == stage || (w < 0 && errno != EINTR)) break;
    usleep(10000);
  }
  if (w != stage) { if (w == 0 || errno == EINTR) owner_kill_scanner(stage); close(ready[0]); return -1; }
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { close(ready[0]); return -1; }
  uint64_t now = now_ms();
  int ms = now < end ? (int)(end - now) : 0;
  struct pollfd pfd = {.fd = ready[0], .events = POLLIN};
  int n; do n = poll(&pfd, 1, ms); while (n < 0 && errno == EINTR && now_ms() < end);
  char c = 0; ssize_t nr = n > 0 ? read(ready[0], &c, 1) : -1;
  close(ready[0]);
  return nr == 1 && c == 'R' ? 0 : -1;
}
static void owner_reap_snaps(owner_t *o) {
  for (unsigned i = 0; i < o->nsnaps; i++) if (o->snaps[i] > 0) {
    int st = 0;
    pid_t r = waitpid(o->snaps[i], &st, WNOHANG);
    if (r == o->snaps[i]) {
      if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { say("DART snapshot child %d failed", (int)r); o->snap_failed = 1; }
      o->snaps[i] = 0;
    } else if (r < 0 && errno != EINTR) { say("DART snapshot child could not be reaped"); o->snap_failed = 1; o->snaps[i] = 0; }
  }
}
// Signals are queued on the supervisor's existing kqueue. 100 ms polling also detects server exit even if kevent
// process registration is unavailable. The detached logger drains the server PTY independently.
static void owner_tick(owner_t *o, unsigned ms) {
  owner_reap_snaps(o);
  struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
  struct kevent ev[16];
  int n = kevent(g_kq, NULL, 0, ev, 16, &t);
  for (int i = 0; i < n; i++) if (ev[i].filter == EVFILT_SIGNAL && !o->sig) o->sig = (int)ev[i].ident;
}
static int owner_server_alive(owner_t *o) {
  if (o->server <= 0 || o->server_dead || o->server_unknown) return 0;
  pid_t w;
#ifdef ICUDAD_OWNER_TEST
  if (getenv("ICUDA_OWNER_TEST_UNREAP_SERVER") && o->sockino) { errno = ECHILD; w = -1; }
  else
#endif
    w = waitpid(o->server, &o->server_status, WNOHANG);
  if (w == 0 || (w < 0 && errno == EINTR)) return 1;
  if (w != o->server) {
    o->server_unknown = 1;
    say("owned server (pid %d) could not be reaped: %s; its state is unknown", (int)o->server, strerror(errno));
    return 0;
  }
  o->server_dead = 1;
  char d[96]; describe(o->server_status, d, sizeof(d));
  say("owned server (pid %d) %s", (int)o->server, d);
  return 0;
}
// Store only the DART property, not the full I/O registry. A failed ioreg is a failed snapshot, not "absent".
static int owner_collect_dart(const char *tool, const char *path) {
  int p[2];
  if (pipe(p)) return -1;
  pid_t child = fork();
  if (child < 0) { close(p[0]); close(p[1]); return -1; }
  if (!child) {
    close(p[0]); dup2(p[1], STDOUT_FILENO); close(p[1]); alarm(9);
    execl(tool, tool, "-l", "-w0", (char *)NULL); _exit(127);
  }
  close(p[1]);
  FILE *in = fdopen(p[0], "r");
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
  if (!in || !out) {
    if (in) fclose(in); else close(p[0]);
    if (out) fclose(out); else if (fd >= 0) close(fd);
    kill(child, SIGKILL); (void)waitpid(child, NULL, 0); return -1;
  }
  fprintf(out, "when=%lld\n", (long long)time(NULL));
  char *line = NULL; size_t cap = 0; unsigned found = 0;
  while (getline(&line, &cap, in) >= 0) {
    char *at = strstr(line, "\"pci-dart-error-data\" = <");
    if (at) { char *end = strchr(at, '>'); if (end) { end[1] = 0; fprintf(out, "%s\n", at); found++; } }
  }
  free(line); int bad = ferror(in); fclose(in);
  int st = 0; pid_t w; do w = waitpid(child, &st, 0); while (w < 0 && errno == EINTR);
  if (!found) fprintf(out, "pci-dart-error-data: absent\n");
  if (fclose(out)) bad = 1;
  return bad || w != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0 ? -1 : 0;
}
static void owner_snap(owner_t *o, unsigned delay) {
  if (o->nsnaps == sizeof(o->snaps) / sizeof(o->snaps[0])) { say("DART snapshot: too many pending children"); o->snap_failed = 1; return; }
  char path[PATH_MAX];
  if (snprintf(path, sizeof(path), "%s/dart-%llu-%u-%us.txt", o->snapdir, (unsigned long long)now_ms(), o->deaths, delay) >= (int)sizeof(path)) {
    say("DART snapshot path too long"); o->snap_failed = 1; return;
  }
  pid_t p = fork();
  if (p < 0) { say("DART snapshot fork: %s", strerror(errno)); o->snap_failed = 1; return; }
  if (!p) {
    for (int i = 1; i < NSIG; i++) if (i != SIGKILL && i != SIGSTOP) signal(i, SIG_DFL);
    alarm(delay + 10);
    if (delay) sleep(delay);
    int z = open("/dev/null", O_WRONLY); if (z >= 0) { dup2(z, STDERR_FILENO); close(z); }
#ifdef ICUDAD_OWNER_TEST
    const char *tool = getenv("ICUDA_OWNER_TEST_IOREG");
    if (!tool || tool[0] != '/') _exit(1);
#else
    const char *tool = "/usr/sbin/ioreg";
#endif
    _exit(owner_collect_dart(tool, path) == 0 ? 0 : 1);
  }
  o->snaps[o->nsnaps++] = p;
  say("DART snapshot scheduled at +%u s: %s", delay, path);
}
static void owner_snap_finish(owner_t *o) {
  uint64_t end = now_ms() + 11000;
  for (;;) {
    owner_reap_snaps(o); int pending = 0;
    for (unsigned i = 0; i < o->nsnaps; i++) if (o->snaps[i] > 0) pending = 1;
    if (!pending) return;
    if (now_ms() >= end) {
      o->snap_failed = 1;
      for (unsigned i = 0; i < o->nsnaps; i++) if (o->snaps[i] > 0) (void)kill(o->snaps[i], SIGKILL);
      uint64_t reap_end = now_ms() + OWNER_REAP_MS;
      while (now_ms() < reap_end) {
        owner_reap_snaps(o); int left = 0;
        for (unsigned i = 0; i < o->nsnaps; i++) if (o->snaps[i] > 0) left = 1;
        if (!left) return;
        usleep(10000);
      }
      say("DART snapshot children could not be reaped within the bound");
      return;
    }
    owner_tick(o, OWNER_TICK_MS);
  }
}
// Only previously spawned children are signalled. A failed reap is never treated as an exit or verified clear.
// 0 reaped, 1 timed out with the child still waitable, -1 the child's identity/reap could not be established.
static int owner_reap_killed(owner_t *o, pid_t p, int sig, unsigned ms) {
  if (p <= 0) return -1;
  if (kill(p, sig) && errno != ESRCH) return -1;
  uint64_t end = now_ms() + ms;
  for (;;) {
    int st; pid_t w = waitpid(p, &st, WNOHANG);
    if (w == p) {
      if (p == o->server) { char d[96]; describe(st, d, sizeof(d)); say("owned server (pid %d) %s", (int)p, d); }
      return 0;
    }
    if (w < 0 && errno != EINTR) return -1;
    if (now_ms() >= end) return 1;
    owner_tick(o, OWNER_TICK_MS);
  }
}
// Only a previously observed owned socket may be removed after its server has died. lsof matches the exact
// bound path, which is canonical and passed verbatim to both the server and lsof. Ask lsof for any holder
// without connecting: a full listener backlog can make connect fail with ECONNREFUSED. Any diagnostic, timeout,
// unexpected exit or output is unknown/busy. The cooperating lock and the final inode check narrow the remaining
// race; an uncooperative process can still race between that check and unlink.
static int owner_socket_unheld(void) {
  int p[2]; if (pipe(p)) return -1;
  pid_t child = fork();
  if (child < 0) { close(p[0]); close(p[1]); return -1; }
  if (!child) {
    close(p[0]); dup2(p[1], STDOUT_FILENO); dup2(p[1], STDERR_FILENO); close(p[1]);
    execl("/usr/sbin/lsof", "lsof", "-n", "-U", "-a", "-F", "n", "--", g_sock, (char *)NULL);
    _exit(127);
  }
  close(p[1]);
  if (fcntl(p[0], F_SETFL, O_NONBLOCK)) { close(p[0]); owner_kill_scanner(child); return -1; }
  uint64_t end = now_ms() + 2000;
  int output = 0, eof = 0, st = 0; pid_t w = 0;
  for (;;) {
    char buf[1024]; ssize_t n = read(p[0], buf, sizeof(buf));
    if (n > 0) { output = 1; break; }
    if (n == 0) { eof = 1; break; }
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
    if (now_ms() >= end) break;
    struct pollfd f = {.fd = p[0], .events = POLLIN};
    if (poll(&f, 1, 100) < 0 && errno != EINTR) break;
  }
  close(p[0]);
  while (now_ms() < end) {
    w = waitpid(child, &st, WNOHANG);
    if (w == child || (w < 0 && errno != EINTR)) break;
    usleep(10000);
  }
  if (w == 0 || (w < 0 && errno == EINTR)) { owner_kill_scanner(child); return -1; }
  return !output && eof && w == child && WIFEXITED(st) && WEXITSTATUS(st) == 1 ? 0 : -1;
}
// Remove the socket our own (dead or stopped) server bound: only the recorded device and inode, only when lsof
// reports no holder, and only if the path still names that inode right before unlink. 0: removed; -1: refused.
static int owner_remove_recorded_socket(owner_t *o, const struct stat *st) {
  if (!S_ISSOCK(st->st_mode) || !o->sockino || st->st_dev != o->sockdev || st->st_ino != o->sockino) {
    say("refusing to remove socket: it is not our server's recorded socket"); return -1;
  }
  if (owner_socket_unheld()) { say("refusing to remove socket: it is held or its state is unknown"); return -1; }
  struct stat again;
  if (lstat(g_sock, &again) || !S_ISSOCK(again.st_mode) || again.st_dev != st->st_dev || again.st_ino != st->st_ino || unlink(g_sock)) {
    say("refusing to replace changed or inaccessible socket %s", g_sock); return -1;
  }
  return 0;
}
static int owner_start(owner_t *o) {
  pid_t only = 0; int n = owner_servers(&only);
  if (n != 0) { say("refusing to start server: %s", n < 0 ? "cannot check for existing servers" : "a TinyGPU server process already exists"); return -1; }
  struct stat st;
  if (!lstat(g_sock, &st)) {
    if (!S_ISSOCK(st.st_mode) || !o->deaths || !o->sockino || st.st_dev != o->sockdev || st.st_ino != o->sockino) {
      say("refusing to start server: socket path exists and is not our dead server's recorded socket. Operator: if no TinyGPU "
          "server runs (pgrep -fl 'TinyGPU server') and no process holds it (lsof -U | grep tinygpu.sock, under both its "
          "/var and /private/var spellings), remove %s and start the job again", g_sock);
      return -1;
    }
    if (owner_remove_recorded_socket(o, &st)) return -1;
  } else if (errno != ENOENT) { say("refusing: cannot inspect server socket path: %s", strerror(errno)); return -1; }
  int master = -1, slave = -1;
  if (openpty(&master, &slave, NULL, NULL, NULL)) { say("openpty: %s", strerror(errno)); return -1; }
  if (owner_logger_start(master)) {
    say("refusing to start server: detached PTY logger could not start"); close(master); close(slave); return -1;
  }
  pid_t p = fork();
  if (p < 0) { say("server fork: %s", strerror(errno)); close(master); close(slave); return -1; }
  if (!p) {
    close(master);
    if (login_tty(slave)) _exit(127);
    for (int i = 1; i < NSIG; i++) if (i != SIGKILL && i != SIGSTOP) signal(i, SIG_DFL);
    signal(SIGHUP, SIG_IGN);
    sigset_t empty; sigemptyset(&empty); sigprocmask(SIG_SETMASK, &empty, NULL);
    execl(o->app, o->app, "server", g_sock, (char *)NULL); _exit(127);
  }
  close(master); close(slave);
  o->server = p; o->server_dead = 0; o->server_unknown = 0;
  say("owned server started, pid %d; waiting at most %lu ms for %s", (int)p, o->wait_ms, g_sock);
  uint64_t end = now_ms() + o->wait_ms;
  while (now_ms() < end) {
    if (!owner_server_alive(o)) return -2;
    if (o->sig && o->deaths == 0) return -1;
    if (!lstat(g_sock, &st) && S_ISSOCK(st.st_mode)) {
      n = owner_servers(&only);
      if (n == 1 && only == p) {
        o->sockdev = st.st_dev; o->sockino = st.st_ino; o->next_scan = now_ms() + 500;
        say("owned server socket ready (dev %llu inode %llu)", (unsigned long long)o->sockdev, (unsigned long long)o->sockino);
        return 0;
      }
      if (n < 0 || n > 1 || (n == 1 && only != p)) { say("refusing: duplicate or unknown server during startup"); return -1; }
    }
    owner_tick(o, OWNER_TICK_MS);
  }
  say("owned server socket did not appear within %lu ms", o->wait_ms);
  return -1;
}
static int owner_integrity(owner_t *o) {
  struct stat st; pid_t only = 0;
  if (lstat(g_sock, &st) || !S_ISSOCK(st.st_mode) || st.st_dev != o->sockdev || st.st_ino != o->sockino) {
    say("ALERT: server socket inode changed or disappeared; foreign server is not signalled"); return -1;
  }
  int n = owner_servers(&only);
  if (n != 1 || only != o->server) { say("ALERT: expected exactly owned server pid %d, found %d (last pid %d); foreign server is not signalled", (int)o->server, n, (int)only); return -1; }
  return 0;
}
static int owner_clear(owner_t *o, const char *why) {
  if (!owner_server_alive(o)) return -2;
  if (owner_integrity(o)) return owner_server_alive(o) ? -1 : -2;
  char dl[32]; snprintf(dl, sizeof(dl), "%lu", g_clear_deadline_ms);
  char *av[] = {(char *)g_bmclear, "--sock", (char *)g_sock, "--deadline-ms", dl, NULL};
  pid_t p; int rc = spawn(&p, av);
  if (rc) { say("owned-server clear could not start: %s", strerror(rc)); return -1; }
  say("owned-server clear started (pid %d): %s", (int)p, why);
  uint64_t end = now_ms() + g_clear_deadline_ms + 2 * 5000 + 3000 + 1500;
  for (;;) {
    int st; pid_t w;
#ifdef ICUDAD_OWNER_TEST
    if (getenv("ICUDA_OWNER_TEST_UNREAP_CLEAR")) { errno = ECHILD; w = -1; }
    else
#endif
      w = waitpid(p, &st, WNOHANG);
    if (w == p) {
      if (!owner_server_alive(o)) return -2;
      int good = WIFEXITED(st) && WEXITSTATUS(st) == 0 && owner_integrity(o) == 0;
      if (!good && !owner_server_alive(o)) return -2;
      say("owned-server clear %s", good ? "verified bus master off" : "NOT verified"); return good ? 0 : -1;
    }
    if (w < 0 && errno != EINTR) { say("clear helper could not be reaped; refusing another session"); o->helper_unreaped = 1; return -3; }
    if (!owner_server_alive(o)) {
      if (owner_reap_killed(o, p, SIGKILL, OWNER_REAP_MS)) { o->helper_unreaped = 1; return -3; }
      return -2;
    }
    if (now_ms() >= o->next_scan) {
      o->next_scan = now_ms() + 500;
      if (owner_integrity(o)) {
        if (owner_reap_killed(o, p, SIGKILL, OWNER_REAP_MS)) { o->helper_unreaped = 1; return -3; }
        return owner_server_alive(o) ? -1 : -2;
      }
    }
    if (now_ms() >= end) {
      if (owner_reap_killed(o, p, SIGKILL, OWNER_REAP_MS)) { o->helper_unreaped = 1; return -3; }
      say("owned-server clear timed out"); return -1;
    }
    owner_tick(o, OWNER_TICK_MS);
  }
}
static int owner_server_stop(owner_t *o, int force) {
  if (o->server > 0 && !o->server_dead) {
    int rc;
    if (force) {
      rc = owner_reap_killed(o, o->server, SIGKILL, OWNER_REAP_MS);
    } else if ((rc = owner_reap_killed(o, o->server, SIGTERM, OWNER_SERVER_STOP_MS)) == 1) {
      say("owned server did not exit after SIGTERM; SIGKILL");
      rc = owner_reap_killed(o, o->server, SIGKILL, OWNER_REAP_MS);
    }
    if (rc) { say("owned server could not be reaped: stop NOT verified"); return -1; }
    o->server_dead = 1;
    say("owned server stopped after a verified clear");
    // TinyGPU leaves its socket file behind on SIGTERM (seen on the card 2026-11-23), and the next start refuses a
    // socket it did not record. Remove ours now, under the same checks as after a death; never after an integrity
    // failure (the path may name a foreign listener's socket).
    struct stat st;
    if (!force && !lstat(g_sock, &st)) {
      if (owner_remove_recorded_socket(o, &st)) say("WARNING: the stopped server's socket %s was left in place; the next start will refuse it", g_sock);
      else say("removed the stopped server's socket");
    }
  }
  return 0;
}

// -3: clear helper unreaped; -2: server death/unknown; -1: failure; 0: verified. Never start icudad after failure.
static int owner_boot(owner_t *o, char **iv) {
  int started = owner_start(o);
  if (started) return started;
  int c = owner_clear(o, "before icudad");
  if (c) return c;
  if (o->sig) return 0;
  int rc = spawn(&o->daemon, iv);
  if (rc) { say("icudad could not start: %s", strerror(rc)); return -1; }
  say("icudad started, pid %d", (int)o->daemon);
  return 0;
}
static int owner_main(const char *app, const char *snapdir, unsigned long wait_ms, unsigned long grace_s, char **iv) {
  owner_t o = {.app = app, .snapdir = snapdir, .wait_ms = wait_ms, .grace_s = grace_s, .lockfd = -1};
#ifdef ICUDAD_OWNER_TEST
  if (tg_is_real_socket(g_sock)) { say("test owner refuses real socket"); return 2; }
#endif
  struct stat dir;
  if (stat(snapdir, &dir) || !S_ISDIR(dir.st_mode)) { say("refusing: snapshot directory is not accessible"); return 2; }
  if (owner_lock(&o)) { say("refusing: cannot acquire card-wide server ownership lock"); return 2; }
  int result = 3, unverified = 1, first, st = 0, integrity_failed = 0;
  uint64_t stop_at = 0;
  first = owner_boot(&o, iv);
  if (first == -3) { unverified = 1; if (o.server_dead || o.server_unknown) goto server_died; goto done; }
  if (first == -1) goto done;
  if (first == -2) goto server_died;
  unverified = 0;
  if (o.sig && !o.daemon) { result = 0; goto done; }
  unverified = 1;
watch_daemon:
  for (;;) {
    if (!owner_server_alive(&o)) goto server_died;
    pid_t w = waitpid(o.daemon, &st, WNOHANG);
    if (w == o.daemon) {
      o.daemon = 0;
      if (!owner_server_alive(&o)) goto server_died;
      break;
    }
    if (w < 0 && errno != EINTR) { say("icudad could not be reaped"); goto done; }
    if (!stop_at && (o.sig || now_ms() >= o.next_scan)) {
      if (!o.sig) { o.next_scan = now_ms() + 500; if (owner_integrity(&o)) integrity_failed = 1; }
      if (o.sig || integrity_failed) {
        int sig = o.sig ? o.sig : SIGTERM;
        say("%s: stopping icudad first (pid %d)", integrity_failed ? "integrity failure" : sname(sig), (int)o.daemon);
        if (kill(o.daemon, sig) && errno != ESRCH) goto done;
        stop_at = now_ms();
      }
    }
    if (stop_at && now_ms() - stop_at >= o.grace_s * 1000u) {
      say("icudad stop grace expired: SIGKILL, then bounded clear");
      if (owner_reap_killed(&o, o.daemon, SIGKILL, OWNER_REAP_MS)) goto done;
      o.daemon = 0;
      if (!integrity_failed) {
        int c = owner_clear(&o, "after stop grace");
        if (c == -2 || (c == -3 && (o.server_dead || o.server_unknown))) goto server_died;
        if (c == 0) { unverified = 0; result = 0; }
      }
      goto done;
    }
    owner_tick(&o, OWNER_TICK_MS);
  }
  o.daemon = 0;
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
    say("icudad exited 0: its own verified clear"); unverified = 0; result = integrity_failed ? 3 : 0;
  } else if (!integrity_failed) {
    char d[96]; describe(st, d, sizeof(d)); say("icudad %s", d);
    int c = owner_clear(&o, "after icudad exit");
    if (c == -2 || (c == -3 && (o.server_dead || o.server_unknown))) goto server_died;
    if (c == 0) { unverified = 0; result = 1; }
  }
  goto done;
server_died:
  if (o.server_unknown) {
    say("server state is unknown: not signalling it or restarting; icudad's parent watch will attempt its own clear");
    unverified = 1;
    goto done;
  }
  unverified = 1;  // no replacement has established a verified clear yet
  o.deaths++;
  say("owned server death %u: taking DART snapshots at once and after 5 s", o.deaths);
  owner_snap(&o, 0); owner_snap(&o, 5);
  if (o.daemon > 0) {
    say("server is gone: SIGKILL and reap icudad before restarting it");
    if (owner_reap_killed(&o, o.daemon, SIGKILL, OWNER_REAP_MS)) goto done;
    o.daemon = 0;
  }
  // Even if stop was requested, one recovery is needed to clear what the dead server left behind.
  if (o.helper_unreaped) { say("clear helper is unreaped: not starting another session"); goto done; }
  if (o.deaths > OWNER_RESTARTS) { say("owned server restart limit reached; exiting for attention"); goto done; }
  say("restarting owned server immediately (limit %d restart per supervisor run)", OWNER_RESTARTS);
  first = owner_boot(&o, iv);
  if (first == -3) { unverified = 1; if (o.server_dead || o.server_unknown) goto server_died; goto done; }
  if (first == -2) goto server_died;
  if (first != 0) goto done;
  unverified = 0;
  if (o.sig && !o.daemon) { result = 0; goto done; }
  stop_at = 0; integrity_failed = 0; unverified = 1;
  goto watch_daemon;
done:
  if (unverified && o.server > 0 && !o.server_dead) {
    result = 3;
    say("ALERT: no verified clear; not signalling the server; exiting 3. Operator: keep the server running, verify bus master off through a safe clear before stopping it or starting another session");
  }
  // Recheck immediately before a graceful stop: TinyGPU may unlink its socket on exit, so after replacement it must be
  // SIGKILLed rather than allowed to unlink the foreign listener's pathname.
  if (!unverified && o.server > 0 && !o.server_dead) {
    if (owner_integrity(&o)) { integrity_failed = 1; result = 3; }
    if (owner_server_stop(&o, integrity_failed)) result = 3;
  }
  owner_snap_finish(&o);
  if (o.snap_failed) result = 3;
  if (o.lockfd >= 0) close(o.lockfd);
  return result;
}
