// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/err.c.
// Audit: docs/audit/A-B-transport-teardown.md (read line by line for the crash path, H3; no verdict of its own).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// One error slot per thread. Every entry point returns a status and leaves the detail here, because a driver failure is
// usually one sentence ("bar 1 is 256 MB, the ring does not fit") that the caller should print verbatim.
//
// A success does not clear it. That is deliberate: a caller that notices a failure and then prints the reason has made
// several successful calls in between - looking up a status string, asking what device it had - and clearing on success
// would leave it printing "no error" for a call that plainly failed.
#include "tinynv_internal.h"
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>

static _Thread_local char g_err[512];
// Port-status (nv_io.h:22 / err.c:55, module D): the session's first failure, as the transport recorded it when it
// latched (icd_state's reason: claimed once, atomically, by icd_latch), noted on each thread that has seen the session
// fail. Every later message on that thread carries it unless it already says it, so a follow-on ("reads all ones:
// fallen off the bus") no longer replaces the refused read that caused it, and a thread that only met the session
// already lost still says why. Both slots are stamped with the process that wrote them: a forked child inherits the
// opener's thread-local copies, and must neither report the opener's failure as its own nor append the opener's cause.
//
// The cause also belongs to ONE session (verifier, 2026-11-20): a closed session's cause was appended to a later,
// healthy session's messages, and a new session at a reused address kept the old cause in place of its own. And with two
// sessions live (second verifier), a failed one's cause was appended to a message about the healthy one. A message
// here does not say which session it is about, so the slot is keyed by the session's serial (icd_dev_t.serial, unique
// per open, so a reused address is a different key) and the cause is appended only while that session is the one this
// process has open (icd_sole_session): then the message can be about no other. With several open, a message is left as
// its caller wrote it - the cause may be missing, never someone else's. A caller that knows its session says its cause
// itself (tinynv_fail_xport, tinynv_gpu_lost_fail read icd_state).
static _Thread_local char g_cause[256];
static _Thread_local pid_t g_err_pid, g_cause_pid;
static _Thread_local unsigned long g_cause_serial;
void tinynv_note_cause(const void *dev, const char *why) {
  if (!dev || !why || !*why) return;
  snprintf(g_cause, sizeof g_cause, "%s", why);
  g_cause_pid = getpid();
  g_cause_serial = ((const icd_dev_t *)dev)->serial;   // read while the caller holds the session open
}

int tinynv_fail(const char *fmt, ...) {
  // formatted into a scratch buffer first: a caller that passes tinynv_last_error() as an argument would otherwise be
  // reading the destination while vsnprintf writes it, which is undefined and in practice truncates the message
  char tmp[sizeof(g_err)];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  pid_t me = getpid();
  if (g_cause[0] && g_cause_pid == me && g_cause_serial && g_cause_serial == icd_sole_session() && !strstr(tmp, g_cause)) {
    size_t l = strlen(tmp);
    if (l < sizeof tmp - 1) snprintf(tmp + l, sizeof tmp - l, " [the session's first failure: %s]", g_cause);
  }
  memcpy(g_err, tmp, sizeof(g_err));
  g_err_pid = me;
  return -1;
}

int tinynv_fail_xport(icd_dev_t *d, int rc, const char *what) {
  const char *s = rc == ICD_REFUSED ? "refused by the device side" : rc == ICD_ELOST ? "the session is lost"
                : rc == ICD_EINVAL ? "refused as out of contract" : rc == ICD_EFORK ? "this process is a forked child of the opener"
                : rc == ICD_EFULL ? "a transport limit was reached" : rc == ICD_EBUSY ? "re-entered from a signal handler" : "failed";
  char why[256] = "";
  if (!d || icd_state(d, why, sizeof why) == ICD_ST_OK) why[0] = 0;
  const char *detail = why[0] ? why : icd_last_error();
  return tinynv_fail("%s: %s%s%s%s", what, s, detail && *detail ? " (" : "", detail ? detail : "", detail && *detail ? ")" : "");
}

// Written for the port: the single path from a failed register access (nv_io.h) into the driver's state. The transport
// latches what it must (a lost connection, a misuse); a refusal or a full queue it leaves the session intact for. The
// driver cannot go on past a register access it could not make, so it latches those itself, with the access named.
// Only the access that ended the session is reported to tinynv_last_error: later ones would overwrite the cause.
void tinynv_io_fail(icd_bar_t *m, int rc, int pre, const char *op, uint64_t off, size_t n) {
  char what[160];
  snprintf(what, sizeof what, "register %s of %zu bytes at bar %d + 0x%llx", op, n, m->index, (unsigned long long)off);
  if (!m->dev) { tinynv_fail("a %s on a window that is not open", what); return; }
  if (rc != ICD_ELOST && rc != ICD_EFORK && icd_state(m->dev, NULL, 0) == ICD_ST_OK)
    icd_latch(m->dev, ICD_ST_LOST, "the driver's %s was %s: it cannot go on without it", what,
              rc == ICD_REFUSED ? "refused by the device side" : rc == ICD_EFULL ? "over a transport limit" : "not made");
  // the session's own record of why (a forked child's is that it is one), noted for every later message on this thread
  char why[256] = "";
  int st = icd_state(m->dev, why, sizeof why);
  // Another thread may hold the latch's claim and not have published the state yet (icd_latch: claim, format the
  // reason, then store the state). Reading OK there lost the cause (verifier: 470 of 1600 follow-on messages, 8 threads
  // x 200 sessions). Every path here ends in a latched session, so wait for the reason - bounded, it is a few lines away.
  for (double t0 = tinynv_now_s(); st == ICD_ST_OK && atomic_load(&m->dev->claimed) && tinynv_now_s() - t0 < 1.0;) {
    sched_yield();
    st = icd_state(m->dev, why, sizeof why);
  }
  if (st != ICD_ST_OK) tinynv_note_cause(m->dev, why);
  // reported when this access is the first this thread saw fail, and always in a forked child: its refusal is its own,
  // whatever state it inherited from the opener
  if (pre == ICD_ST_OK || rc == ICD_EFORK || st == ICD_ST_FOREIGN) {
    char a[180];
    snprintf(a, sizeof a, "a %s", what);
    tinynv_fail_xport(m->dev, rc, a);
  }
}

const char *tinynv_last_error(void) { return g_err[0] && g_err_pid == getpid() ? g_err : "no error"; }

double tinynv_now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int g_faithful = -1;

int tinynv_is_faithful(void) {
  if (g_faithful < 0) g_faithful = getenv("TINYNV_FAITHFUL") != NULL;
  return g_faithful;
}

void tinynv_set_faithful(int on) { g_faithful = on ? 1 : 0; }
