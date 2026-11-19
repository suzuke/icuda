// THE CRASH HANDLER, alone in its translation unit so that everything it can reach is checkable
// (libicuda/test/handler_reach.sh: clang's call graph from icd_crash_handler, nm -u of this object, and no indirect
// branch in its code, against the allowlist write, poll, _exit). Design: docs/design.zh-TW.md, decided 1; audit C1,
// H3, M2, M6.
//
// It does exactly this, all async-signal-safe: mark the process crashed (one lock-free atomic store, which every op's
// gate reads, so no new call starts on another thread), write the line icd_crash_install preformatted for this signal
// to fd 2 if fd 2 can take it within 100 ms (a full pipe or a stopped terminal never holds it; EPIPE is harmless, as
// every signal, SIGPIPE included, is blocked while it runs), and _exit(128 + sig). No malloc, no stdio, no lock, and
// NO SESSION: whatever this process had on the wire stays as it was, and the owner outside the process (icudad) sees
// the session end with the process and clears bus mastering on its own intact connection.
#include "internal.h"
#include <poll.h>
#include <unistd.h>

_Atomic int icd_crashed;
char icd_crash_msg[ICD_NSIG][ICD_CRASH_MSG];
_Atomic unsigned long icd_crash_len[ICD_NSIG];

void icd_crash_handler(int sig) {
  atomic_store_explicit(&icd_crashed, 1, memory_order_relaxed);
  unsigned long n = sig > 0 && sig < ICD_NSIG ? atomic_load_explicit(&icd_crash_len[sig], memory_order_relaxed) : 0;
  if (n > 0 && n <= ICD_CRASH_MSG) {
    struct pollfd p = {.fd = 2, .events = POLLOUT, .revents = 0};
    if (poll(&p, 1, 100) == 1 && (p.revents & POLLOUT)) {
      ssize_t w = write(2, icd_crash_msg[sig], (size_t)n);
      (void)w;
    }
  }
  _exit(128 + (sig > 0 && sig < 128 ? sig : 0));
}
