// Private stand-in for APP server SOCK. It uses mock_tg's protocol implementation, never the real card.
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/un.h>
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
static void *write_after_trigger(void *arg) {
  const char *trigger = arg;
  while (access(trigger, F_OK)) usleep(20000);
  static const char line[] = "fake-owned-server: output after supervisor exit\n";
  if (write(STDOUT_FILENO, line, sizeof(line) - 1) != sizeof(line) - 1) _exit(71);
  return NULL;
}
int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "server")) return 2;
  fprintf(stderr, "fake-owned-server: stdout is a tty: %s\n", isatty(STDOUT_FILENO) ? "yes" : "no");
  const char *trigger = getenv("ICUDA_OWNER_WRITE_TRIGGER");
  if (trigger) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, write_after_trigger, (void *)trigger)) return 3;
    pthread_detach(tid);
  }
  const char *holder = getenv("ICUDA_OWNER_HELD_PIDFILE");
  if (holder) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (fd < 0 || strlen(argv[2]) >= sizeof(a.sun_path)) return 4;
    strcpy(a.sun_path, argv[2]);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 4)) return 4;
    pid_t p = fork();
    if (p < 0) return 4;
    if (!p) {
      int z = open("/dev/null", O_RDWR);
      if (z >= 0) { dup2(z, 0); dup2(z, 1); dup2(z, 2); if (z > 2) close(z); }
      execl("/bin/sleep", "sleep", "30", (char *)NULL); _exit(127);
    }
    FILE *f = fopen(holder, "a");
    if (!f) return 4;
    fprintf(f, "%d\n", (int)p); fclose(f);
    fprintf(stderr, "fake-owned-server: socket held by %d\n", (int)p);
    sleep(2);
    return 0;
  }
  if (getenv("ICUDA_OWNER_FAKE_NO_SOCKET")) { for (;;) pause(); }
  char *av[] = {argv[0], "--listen", argv[2], NULL};
  return fake_mock_main(3, av);
}
