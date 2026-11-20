// shim/test/harness.h - the shim tests' case runner: each case runs in a forked child (a fresh runtime: init is once per
// process), its exit status is the verdict, and a crash or sanitizer abort is a failure of that case only.
// New file (no macuda origin). The RED/GREEN convention is test/conntest.c's and libicuda/test/xporttest.c's: with
// --old (the test built against macuda's shim, `make test-shim-red`) the run passes only when every case marked RED fails
// and every case marked GREEN passes; otherwise every case must pass.
#ifndef SHIM_HARNESS_H
#define SHIM_HARNESS_H
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct { const char *name, *finding; int red; int (*fn)(void); } shim_case_t;
#define RED 1
#define GREEN 0

static int h_checks, h_failed;
// inside a case: a failed check prints and makes the case fail
#define CHECK(c, ...) do { h_checks++; if (!(c)) { h_failed++; printf("    check failed (%s:%d): ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static int run_case(const shim_case_t *c) {
  fflush(stdout); fflush(stderr);
  pid_t pid = fork();
  if (pid < 0) { perror("fork"); exit(2); }
  if (pid == 0) {
    alarm(60);   // a hung case fails instead of hanging the suite
    h_checks = h_failed = 0;
    int rc = c->fn();
    fflush(stdout);
    _exit(rc || h_failed || !h_checks ? 1 : 0);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) {}
  if (WIFSIGNALED(st)) { printf("    (killed by signal %d)\n", WTERMSIG(st)); return 1; }
  return WIFEXITED(st) ? WEXITSTATUS(st) != 0 : 1;
}

// argv: [--old] [case names...]
static int run_cases(const char *suite, const shim_case_t *cases, int n, int argc, char **argv) {
  if (getenv("TINYNV_SOCKET") || getenv("TINYNV_PCI")) {
    fprintf(stderr, "%s: TINYNV_SOCKET or TINYNV_PCI is set; these tests never touch a card (run them under env -u)\n", suite);
    return 2;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  int old = argc > 1 && !strcmp(argv[1], "--old");
  int first = 1 + old, ran = 0, bad = 0;
  for (int i = 0; i < n; i++) {
    int pick = argc <= first;
    for (int a = first; a < argc && !pick; a++) pick = !strcmp(argv[a], cases[i].name);
    if (!pick) continue;
    ran++;
    printf("  %-40s %-6s ", cases[i].name, cases[i].finding);
    int failed = run_case(&cases[i]);
    int ok = old ? failed == cases[i].red : !failed;
    if (!ok) bad++;
    if (old) printf("%s (marked %s, %s)\n", ok ? "ok  " : "FAIL", cases[i].red ? "RED" : "GREEN", failed ? "failed" : "passed");
    else printf("%s\n", ok ? "ok" : "FAIL");
  }
  printf("%s%s: %d cases run, %d not as expected\n", suite, old ? " --old" : "", ran, bad);
  return bad || !ran ? 1 : 0;
}
#endif
