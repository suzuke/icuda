// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/err.c.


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


static _Thread_local char g_cause[256];
static _Thread_local pid_t g_err_pid, g_cause_pid;
static _Thread_local unsigned long g_cause_serial;
void tinynv_note_cause(const void *dev, const char *why) {
  if (!dev || !why || !*why) return;
  snprintf(g_cause, sizeof g_cause, "%s", why);
  g_cause_pid = getpid();
  g_cause_serial = ((const icd_dev_t *)dev)->serial;
}

int tinynv_fail(const char *fmt, ...) {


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


// Written for the port
void tinynv_io_fail(icd_bar_t *m, int rc, int pre, const char *op, uint64_t off, size_t n) {
  char what[160];
  snprintf(what, sizeof what, "register %s of %zu bytes at bar %d + 0x%llx", op, n, m->index, (unsigned long long)off);
  if (!m->dev) { tinynv_fail("a %s on a window that is not open", what); return; }
  if (rc != ICD_ELOST && rc != ICD_EFORK && icd_state(m->dev, NULL, 0) == ICD_ST_OK)
    icd_latch(m->dev, ICD_ST_LOST, "the driver's %s was %s: it cannot go on without it", what,
              rc == ICD_REFUSED ? "refused by the device side" : rc == ICD_EFULL ? "over a transport limit" : "not made");

  char why[256] = "";
  int st = icd_state(m->dev, why, sizeof why);


  for (double t0 = tinynv_now_s(); st == ICD_ST_OK && atomic_load(&m->dev->claimed) && tinynv_now_s() - t0 < 1.0;) {
    sched_yield();
    st = icd_state(m->dev, why, sizeof why);
  }
  if (st != ICD_ST_OK) tinynv_note_cause(m->dev, why);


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
