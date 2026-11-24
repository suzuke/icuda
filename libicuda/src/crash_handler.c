


#include "internal.h"
#include <limits.h>
#include <poll.h>
#include <unistd.h>


_Static_assert(ICD_CRASH_MSG <= PIPE_BUF, "the crash line must fit an atomic pipe write");

_Atomic int icd_crashed;
char icd_crash_msg[ICD_NSIG][ICD_CRASH_MSG];
_Atomic unsigned long icd_crash_len[ICD_NSIG];

void icd_crash_handler(int sig) {
  atomic_store_explicit(&icd_crashed, 1, memory_order_seq_cst);
  unsigned long n = sig > 0 && sig < ICD_NSIG ? atomic_load_explicit(&icd_crash_len[sig], memory_order_relaxed) : 0;
  if (n > 0 && n <= ICD_CRASH_MSG) {
    struct pollfd p = {.fd = 2, .events = POLLOUT, .revents = 0};
    if (poll(&p, 1, 0) == 1 && (p.revents & POLLOUT)) {
      ssize_t w = write(2, icd_crash_msg[sig], (size_t)n);
      (void)w;
    }
  }
  _exit(128 + (sig > 0 && sig < 128 ? sig : 0));
}
