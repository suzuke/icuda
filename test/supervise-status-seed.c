// Test-only waitpid interposition: seed status on an incomplete nonblocking wait so a missing reap cannot look successful.
#include <signal.h>
#include <sys/wait.h>
pid_t icuda_test_waitpid(pid_t pid, int *status, int options) {
  pid_t r = waitpid(pid, status, options);
  if (r == 0 && (options & WNOHANG)) *status = SIGKILL;
  return r;
}
