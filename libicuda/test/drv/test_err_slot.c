// Written for module D (port-status: the per-thread first-cause slot, nv_io.h:22 / err.c:55): the reason a session was
// lost has to survive what is said after it. On libicuda's null device (RPC windows) with a wrapper that refuses one
// read, which latches the session LOST with that read named.
//
//   follow    the same thread then says something else ("reads all ones: fallen off the bus", as dev.c:336 does after a
//             read it could not make): the refused read must still be in tinynv_last_error
//   thread    another thread meets the session already lost (its read fails at the gate) and then says something else:
//             its message must carry the first failure too, not only its own follow-on
//   fork      a forked child of the opener: before it does anything its slot is empty (the opener's failure is not
//             its own), and its own refused access says it is a forked child, not the opener's cause
//
// PRE-REGISTERED (before the fix): follow, thread and both fork checks fail (4); the control passes on both builds.
#include "tinynv_internal.h"
#include "nv_io.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static const struct icd_bar_ops *null_win;
static uint64_t refuse_rd_at = ~0ull;
static int w_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  if (off == refuse_rd_at) return icd_fail(ICD_REFUSED, "test: status 1 for the read");
  return null_win->rd(b, off, dst, n);
}
static struct icd_bar_ops wrapped;
static icd_dev_t *d;
static icd_bar_t bar;
static void open_dev(void) {
  if (icd_open_null(ICD_NULL_RPC, &d) != ICD_OK || icd_bar_open(d, 0, 0, 0, &bar) != ICD_OK) {
    printf("null device: %s\n", icd_last_error());
    exit(2);
  }
  null_win = bar.ops;
  wrapped = *null_win;
  wrapped.rd = w_rd;
  wrapped.rd_issue = NULL;
  bar.ops = &wrapped;
}

static char other_err[512];
static void *other(void *arg) {
  (void)arg;
  (void)nv_rd32(&bar, 0x200);   // the session is already lost: refused at the gate
  tinynv_fail("reads all ones: fallen off the bus");
  snprintf(other_err, sizeof other_err, "%s", tinynv_last_error());
  return NULL;
}

int main(void) {
  open_dev();
  { // control: an access that works leaves nothing behind
    (void)nv_rd32(&bar, 0x100);
    CHECK(!nv_dead(d), "control: the session is latched after a read that worked");
  }
  refuse_rd_at = 0x1234;
  (void)nv_rd32(&bar, 0x1234);
  CHECK(nv_dead(d) && strstr(tinynv_last_error(), "refused"), "the refused read is not the first error: %s", tinynv_last_error());
  { // follow
    tinynv_fail("reads all ones: fallen off the bus");
    CHECK(strstr(tinynv_last_error(), "refused") != NULL, "follow: the follow-on replaced the cause: %s", tinynv_last_error());
  }
  { // thread
    pthread_t t;
    pthread_create(&t, NULL, other, NULL);
    pthread_join(t, NULL);
    CHECK(strstr(other_err, "refused") != NULL, "thread: another thread's follow-on does not carry the first failure: %s", other_err);
  }
  { // fork
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      int bad = 0;
      if (strcmp(tinynv_last_error(), "no error")) { printf("  FAIL: fork: the child starts with the opener's error: %s\n", tinynv_last_error()); bad |= 1; }
      (void)nv_rd32(&bar, 0x300);
      if (!strstr(tinynv_last_error(), "forked child")) { printf("  FAIL: fork: the child's refused access does not say it is a forked child: %s\n", tinynv_last_error()); bad |= 2; }
      fflush(stdout);
      _exit(bad);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    int bad = WIFEXITED(st) ? WEXITSTATUS(st) : 4;
    CHECK(!(bad & 1), "fork: (see above) slot inherited");
    CHECK(!(bad & 2), "fork: (see above) child's cause");
    CHECK(!(bad & 4), "fork: the child did not exit cleanly (%#x)", st);
  }
  printf(fails ? "%d of %d checks failed\n" : "error slot: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
