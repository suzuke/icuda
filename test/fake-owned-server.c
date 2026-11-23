// Private stand-in for APP server SOCK. It uses mock_tg's protocol implementation, never the real card.
#include <signal.h>
#include <unistd.h>
static void (*recorded_term)(int);
static void fake_observed_term(int sig) {
  static const char msg[] = "fake-owned-server: received stop signal\n";
  (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
  if (recorded_term) recorded_term(sig);
}
static void (*fake_signal(int sig, void (*handler)(int)))(int) {
  if (sig == SIGTERM || sig == SIGINT) {
    recorded_term = handler;
    return signal(sig, fake_observed_term);
  }
  return signal(sig, handler);
}
#define signal fake_signal
#define main fake_mock_main
#include "../mock/mock_tg.c"
#undef main
#undef signal
int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "server")) return 2;
  fprintf(stderr, "fake-owned-server: stdout is a tty: %s\n", isatty(STDOUT_FILENO) ? "yes" : "no");
  if (getenv("ICUDA_OWNER_FAKE_NO_SOCKET")) { for (;;) pause(); }
  char *av[] = {argv[0], "--listen", argv[2], NULL};
  return fake_mock_main(3, av);
}
