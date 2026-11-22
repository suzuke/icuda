// Linked only into the supervisor fault-injection binary: fail process watches, not signal watches or waits.
#include <errno.h>
#include <sys/event.h>
#include <time.h>

int icuda_test_kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents,
                      const struct timespec *timeout) {
  for (int i = 0; i < nchanges; i++) {
    if (changes[i].filter == EVFILT_PROC) { errno = ENOMEM; return -1; }
  }
  return kevent(kq, changes, nchanges, events, nevents, timeout);
}
