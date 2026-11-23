// One fake DMA mapping and bus-master enable, then idle; no workload loop and no real socket.
#include "../common/tgc.h"
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc != 2 || tg_is_real_socket(argv[1])) return 2;
  signal(SIGPIPE, SIG_IGN);
  alarm(60);
  int fd = tgc_connect_wait(argv[1], 3000);
  if (fd < 0) return 1;
  tg_resp_t r;
  int dmafd = -1;
  if (tgc_rpc(fd, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL)) return 1;
  uint64_t cmd = r.resp0;
  if (tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 20, 0, 0, NULL, 0, &r, NULL, 0, NULL, &dmafd) || dmafd < 0) return 1;
  if (tgc_rpc(fd, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, cmd | TG_PCI_COMMAND_MASTER, NULL, 0, &r, NULL, 0, NULL, NULL)) return 1;
  if (tgc_rpc(fd, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL) || !(r.resp0 & TG_PCI_COMMAND_MASTER)) return 1;
  puts("owner-hold-client: mastering and mapped"); fflush(stdout);
  struct pollfd p = {.fd = fd, .events = POLLIN};
  (void)poll(&p, 1, 60000);
  close(dmafd); close(fd);
  return 0;
}
