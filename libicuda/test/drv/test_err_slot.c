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
//   race      (verifier, 2026-11-20) 8 threads' reads refused at once, 200 sessions: one latches, and each thread's
//             follow-on must carry the session's cause - a thread that lost the latch's claim read the state as OK
//             before the winner published it, and said nothing of the cause (470 of 1600)
//   later     (verifier) the failed session is closed and a new one opened: an unrelated error on the healthy new
//             session must not carry the closed session's cause
//   reuse     (verifier) the new session then fails itself: its follow-on carries ITS cause, also when the device sits
//             at the old one's address (the slot was keyed by address and kept the first)
//   two       (second verifier, 2026-11-20: errslot2 case 1) two sessions open, A fails: a message on the same thread
//             that names no session (about healthy B) must not carry A's cause - exactly the caller's words
//   both      then B fails too: a plain message carries neither (it could be about either)
//   sole      B closed: A is the one session open again, and a plain message carries A's cause, exactly
//
// PRE-REGISTERED (before the fix): follow, thread and both fork checks fail (4); the control passes on both builds.
// PRE-REGISTERED (second verifier's item, before the sole-session key): two and both fail; sole passes on both.
// PRE-REGISTERED (verifier's items, before the serial and the publication wait): race, later and reuse fail.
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

static char race_msg[8][512];
static icd_bar_t race_bar;
static _Atomic int race_go;
static uint64_t race_base = 0x1000;
static int race_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  if (off >= race_base && off < race_base + 8 * 0x10) return icd_fail(ICD_REFUSED, "test: refused read");
  return null_win->rd(b, off, dst, n);
}
static struct icd_bar_ops race_ops;
static void *racer(void *arg) {
  long i = (long)arg;
  while (!atomic_load(&race_go)) {}
  (void)nv_rd32(&race_bar, race_base + (uint64_t)i * 0x10);
  tinynv_fail("reads all ones: fallen off the bus (thread %ld)", i);
  snprintf(race_msg[i], sizeof race_msg[i], "%s", tinynv_last_error());
  return NULL;
}
static void arm_race(void) {
  int bad = 0, rounds = 200;
  for (int r = 0; r < rounds; r++) {
    icd_dev_t *rd;
    if (icd_open_null(ICD_NULL_RPC, &rd) != ICD_OK || icd_bar_open(rd, 0, 0, 0, &race_bar) != ICD_OK) { printf("null: %s\n", icd_last_error()); exit(2); }
    null_win = race_bar.ops;
    race_ops = *null_win; race_ops.rd = race_rd; race_ops.rd_issue = NULL; race_bar.ops = &race_ops;
    pthread_t t[8];
    atomic_store(&race_go, 0);
    for (long i = 0; i < 8; i++) pthread_create(&t[i], NULL, racer, (void *)i);
    atomic_store(&race_go, 1);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    char why[256] = "";
    icd_state(rd, why, sizeof why);
    for (int i = 0; i < 8; i++) if (!why[0] || !strstr(race_msg[i], why)) { if (bad++ < 2) printf("    round %d thread %d: [%s] lacks [%s]\n", r, i, race_msg[i], why); }
    icd_close(rd);
  }
  CHECK(bad == 0, "race: %d of %d follow-on messages lack the session's cause", bad, 8 * rounds);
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
  { // later, then reuse: the failed session closed and a new one begun
    char old_why[256] = "";
    icd_state(d, old_why, sizeof old_why);
    icd_dev_t *old = d;
    icd_close(d);
    refuse_rd_at = ~0ull;
    open_dev();
    printf("    the new session is at %s address\n", d == old ? "the old one's" : "a different");
    tinynv_fail("an unrelated error on the new session");
    CHECK(!strcmp(tinynv_last_error(), "an unrelated error on the new session"),
          "later: a healthy session's error carries a closed session's cause: %s", tinynv_last_error());
    refuse_rd_at = 0x1238;
    (void)nv_rd32(&bar, 0x1238);
    char why[256] = "";
    CHECK(icd_state(d, why, sizeof why) == ICD_ST_LOST && strcmp(why, old_why), "reuse: the new session's cause (%s) is not its own", why);
    tinynv_fail("reads all ones: fallen off the bus");
    char want[512];
    snprintf(want, sizeof want, "reads all ones: fallen off the bus [the session's first failure: %s]", why);
    CHECK(!strcmp(tinynv_last_error(), want), "reuse: the follow-on does not carry the new session's cause, exactly: %s",
          tinynv_last_error());
    icd_close(d);
  }
  { // two, both, sole: two sessions open on this thread
    icd_dev_t *A, *B;
    icd_bar_t ba, bb;
    open_dev(); A = d; ba = bar;
    open_dev(); B = d; bb = bar;
    ba.ops = bb.ops = &wrapped;
    refuse_rd_at = 0x1240;
    (void)nv_rd32(&ba, 0x1240);
    char wa[256] = "", wb[256] = "";
    CHECK(icd_state(A, wa, sizeof wa) == ICD_ST_LOST && icd_state(B, NULL, 0) == ICD_ST_OK, "two: A did not fail alone");
    tinynv_fail("an unrelated error on the healthy session B");
    CHECK(!strcmp(tinynv_last_error(), "an unrelated error on the healthy session B"),
          "two: a message about the healthy session carries the failed one's cause: %s", tinynv_last_error());
    refuse_rd_at = 0x1244;
    (void)nv_rd32(&bb, 0x1244);
    CHECK(icd_state(B, wb, sizeof wb) == ICD_ST_LOST && strcmp(wa, wb), "both: B did not fail with a cause of its own");
    tinynv_fail("reads all ones");
    CHECK(!strcmp(tinynv_last_error(), "reads all ones"), "both: with two sessions failed a plain message carries one "
          "of their causes: %s", tinynv_last_error());
    icd_close(B);
    (void)nv_rd32(&ba, 0x1248);   // A again: refused at the gate, its cause noted
    tinynv_fail("reads all ones");
    char want[512];
    snprintf(want, sizeof want, "reads all ones [the session's first failure: %s]", wa);
    CHECK(!strcmp(tinynv_last_error(), want), "sole: with A the one session open, its follow-on lacks its cause: %s",
          tinynv_last_error());
    icd_close(A);
    refuse_rd_at = ~0ull;
  }
  arm_race();
  printf(fails ? "%d of %d checks failed\n" : "error slot: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
