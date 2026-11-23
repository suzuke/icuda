// Private stand-in for APP server SOCK. It uses mock_tg's protocol implementation, never the real card.
#define main fake_mock_main
#include "../mock/mock_tg.c"
#undef main
int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "server")) return 2;
  fprintf(stderr, "fake-owned-server: stdout is a tty: %s\n", isatty(STDOUT_FILENO) ? "yes" : "no");
  if (getenv("ICUDA_OWNER_FAKE_NO_SOCKET")) { for (;;) pause(); }
  char *av[] = {argv[0], "--listen", argv[2], NULL};
  return fake_mock_main(3, av);
}
