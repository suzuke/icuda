// THE CRASH HANDLER, alone in its translation unit so that everything it can reach is checkable
// (libicuda/test/handler_reach.sh: clang's call graph from icd_crash_handler, nm -u of this object, and no indirect
// branch in its code, against the allowlist write, poll, _exit). Design: docs/design.zh-TW.md, decided 1; audit C1,
// H3, M2, M6.
//
// It does exactly this, all async-signal-safe: mark the process crashed (one lock-free atomic store, FIRST: every op's
// gate reads it, so no new call starts on another thread, and tg_conn reads it before every send(2) - the stop flag of
// tg_conn_set_stop - so a write already running on another thread sends no new header and no further piece of its
// payload), write the line icd_crash_install preformatted for this signal to fd 2 only if fd 2 can take it NOW (poll
// with no wait: the handler must reach _exit at once, and a full pipe or a stopped terminal costs the line, not the
// exit; a pipe or socket that polls writable takes a line this short, under PIPE_BUF, without blocking; EPIPE is
// harmless, as every signal, SIGPIPE included, is blocked while it runs), and _exit(128 + sig). No malloc, no stdio, no lock, and
// NO SESSION: whatever this process had on the wire stays as it was, and the owner outside the process (icudad) sees
// the session end with the process and clears bus mastering on its own intact connection.
#include "internal.h"
#include <limits.h>
#include <poll.h>
#include <unistd.h>

// a line no longer than PIPE_BUF is written whole or not at all, and a pipe polls writable only with PIPE_BUF free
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
