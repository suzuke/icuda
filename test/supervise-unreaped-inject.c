// Test-only syscall interposition. Simulate a non-reapable exited child, or a live child with an ambiguous wait error.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static pid_t first_child;
static int saw_exit, synthetic_event;
int icuda_q5_kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents,
                    const struct timespec *timeout) {
  int first_watch = 0;
  for (int i = 0; i < nchanges; i++)
    if (changes[i].filter == EVFILT_PROC && !first_child) { first_child = (pid_t)changes[i].ident; first_watch = 1; }
  const char *mode = getenv("Q5_INJECT");
  if (!changes && first_child && mode && !strcmp(mode, "live") && !synthetic_event) {
    const char *ready = getenv("Q5_READY");
    for (int i = 0; i < 200 && ready && access(ready, F_OK); i++) usleep(10000);
    synthetic_event = 1; saw_exit = 1;
    EV_SET(events, (uintptr_t)first_child, EVFILT_PROC, 0, NOTE_EXIT, 0, NULL);
    return 1;
  }
  int rc = kevent(kq, changes, nchanges, events, nevents, timeout);
  if (first_watch && rc == 0 && mode && !strcmp(mode, "dead")) {
    const char *ready = getenv("Q5_READY");
    if (ready) { int fd = open(ready, O_WRONLY | O_CREAT | O_EXCL, 0600); if (fd >= 0) close(fd); }
  }
  for (int i = 0; i < rc; i++)
    if (events[i].filter == EVFILT_PROC && events[i].ident == (uintptr_t)first_child && (events[i].fflags & NOTE_EXIT)) saw_exit = 1;
  return rc;
}
pid_t icuda_q5_waitpid(pid_t pid, int *status, int options) {
  const char *mode = getenv("Q5_INJECT");
  if (mode && pid == first_child && (options & WNOHANG)) {
    if (!strcmp(mode, "live") && saw_exit) { errno = ECHILD; return -1; }
    if (!strcmp(mode, "dead")) return 0;
  }
  return waitpid(pid, status, options);
}
