


// Installing the crash handler (crash_handler.c). Replaces macuda's catch_the_ways_out / quiesce_and_continue
// (macuda 523fe40 cuda-shim/libtinynv/src/tinynv.c:200-321), which ran the whole teardown on the session socket from
// the handler (audit C1, H3) and installed over anything (M6).
#include "internal.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static const int g_sigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGTRAP, SIGINT, SIGTERM, SIGHUP, SIGQUIT};
#define NS ((int)(sizeof(g_sigs) / sizeof(g_sigs[0])))
static struct sigaction g_prev[NS];
static volatile sig_atomic_t g_mine[NS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *sig_name(int s) {
  switch (s) {
  case SIGSEGV: return "SIGSEGV"; case SIGBUS: return "SIGBUS"; case SIGABRT: return "SIGABRT"; case SIGILL: return "SIGILL";
  case SIGFPE: return "SIGFPE"; case SIGTRAP: return "SIGTRAP"; case SIGINT: return "SIGINT"; case SIGTERM: return "SIGTERM";
  case SIGHUP: return "SIGHUP"; case SIGQUIT: return "SIGQUIT"; default: return "?";
  }
}

int icd_crash_install(void) {
  pthread_mutex_lock(&g_lock);
  char missing[160] = "";
  int bad = 0, err = 0;


  stack_t cur;
  if (sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_DISABLE)) {
    size_t sz = 64 * 1024;
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED) {
      stack_t ss = {.ss_sp = p, .ss_size = sz, .ss_flags = 0};
      if (sigaltstack(&ss, NULL)) munmap(p, sz);
    }
  }
  for (int i = 0; i < NS; i++) {
    int s = g_sigs[i];
    if (g_mine[i] || s >= ICD_NSIG) continue;
    struct sigaction old;

    if (sigaction(s, NULL, &old)) { err = errno; bad++; snprintf(missing + strlen(missing), sizeof missing - strlen(missing), " %s", sig_name(s)); continue; }
    if ((old.sa_flags & SA_SIGINFO) || old.sa_handler != SIG_DFL) continue;

    int n = snprintf(icd_crash_msg[s], ICD_CRASH_MSG,
                     "libicuda: %s: exiting without touching the GPU session; its owner (icudad) clears bus mastering "
                     "when the session ends\n", sig_name(s));
    atomic_store(&icd_crash_len[s], n > 0 && n < ICD_CRASH_MSG ? (unsigned long)n : 0ul);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = icd_crash_handler;
    sigfillset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_RESETHAND;
    if (sigaction(s, &sa, &g_prev[i]) == 0) g_mine[i] = 1;
    else { err = errno; bad++; snprintf(missing + strlen(missing), sizeof missing - strlen(missing), " %s", sig_name(s)); }
  }
  pthread_mutex_unlock(&g_lock);
  if (bad) return icd_fail(ICD_EINVAL, "the crash handler is not installed for%s (sigaction: %s)", missing, strerror(err));
  return ICD_OK;
}

void icd_crash_uninstall(void) {
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < NS; i++)
    if (g_mine[i]) { sigaction(g_sigs[i], &g_prev[i], NULL); g_mine[i] = 0; }
  pthread_mutex_unlock(&g_lock);
}


void icd_crash_atfork_child(void) {
  for (int i = 0; i < NS; i++)
    if (g_mine[i]) { sigaction(g_sigs[i], &g_prev[i], NULL); g_mine[i] = 0; }
}
