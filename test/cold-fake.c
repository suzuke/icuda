// Private-session helper used only by cold integration tests. It turns on mock bus mastering, then exits or hangs.
#include "../common/tgc.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
  if (argc != 3 || strcmp(argv[1], "--fd")) return 2;
  int fd = atoi(argv[2]);
  const char *mode = getenv("COLD_FAKE_MODE");
  if (!mode) return 2;
  signal(SIGPIPE, SIG_IGN); alarm(60);
  tg_resp_t r;
  if (tgc_rpc(fd, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 6, NULL, 0, &r, NULL, 0, NULL, NULL)) return 3;
  fprintf(stderr, "cold-fake: wrote bus master on (%s)\n", mode);
  // Even a mutant that forgets SIGKILL leaves no indefinitely running test child.
  if (!strcmp(mode, "hang")) { sleep(4); return 0; }
  if (!strcmp(mode, "crash")) return 17;
  return 0;
}
