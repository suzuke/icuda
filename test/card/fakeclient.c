// card_fakeclient: the stand-in for macuda's llama-simple-null in the card fault test's mock rehearsal
// (test/card/kill-client-test.sh, `make test-card-mock`). It is started by test/card/kill-client.sh exactly where the
// real run starts the macuda binary, with the same environment, so the script's path is the same: it reads
// TINYNV_SOCKET as libtinynv does (tinynv.c:463), says on stderr what libtinynv says when its watchdog is off
// (pci_tinygpu.c:628-631), and writes a growing stdout, as a decode does, for the script's trigger.
//
//   TINYNV_SOCKET=PATH card_fakeclient [MODE]
//     dma         (default) CFG_READ PCI_COMMAND, MAP_BAR 0, one MAP_SYSMEM_FD (DMA mapped: icudad recycles the session
//                 after its clear, as with the real client), CFG_WRITE PCI_COMMAND with bit 2 set (bus mastering on),
//                 read back; then "running" on stdout and, until killed, 4 KB posted MMIO_WRITEs with a 4-byte
//                 MMIO_READ fence every 16, one line of stdout per fence.
//     early       CFG_READ, MAP_BAR, then "running" and reads only, never a write: killed before it turns bus
//                 mastering on.
//     exit-early  one CFG_READ, then exits 3 by itself, before "running": the client the script must not call killed.
//     finish      as dma, but 200 batches, then bus mastering turned off and read back, and exit 0 (stage 1, --no-kill).
//     finish-nobm as finish, but bus mastering is never turned on (stage 1 must not PASS: the card was not used).
//     dma-pair    as dma, holding a socketpair besides (the script's pairing check (a) must refuse the kill).
//     dma-server  as dma, also connected straight to $CARD_FAKE_SERVER (the server's socket; check (b) must refuse).
//     dma-sink    as dma, with a datagram socket connected to $CARD_FAKE_SINK, a receiver other processes are connected
//                 to too, as every program that logs is to /var/run/syslog; nothing is sent (the pairing checks must
//                 leave that shared sink out and let the kill go).
// Every TINYNV_* and TINYGPU_APP variable it has is printed on stderr ("card_fakeclient: env ..."), for the tests.
// It stops by itself after 120 s, so a run that went wrong leaves nothing behind for long.
// Exit: 0 finish; 1 transport failure; 2 usage; 3 exit-early.
#include "../../common/tgc.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

extern char **environ;

static int env_is(const char *k, const char *v) { const char *e = getenv(k); return e && !strcmp(e, v); }

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "dma";
  static const char *modes[] = {"dma", "early", "exit-early", "finish", "finish-nobm", "dma-pair", "dma-server", "dma-sink"};
  int known = 0;
  for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) known |= !strcmp(mode, modes[m]);
  if (argc > 2 || !known) {
    fprintf(stderr, "usage: TINYNV_SOCKET=PATH card_fakeclient [dma|early|exit-early|finish|finish-nobm|dma-pair|dma-server|dma-sink]\n");
    return 2;
  }
  for (char **e = environ; *e; e++)
    if (!strncmp(*e, "TINYNV_", 7) || !strncmp(*e, "TINYGPU_APP=", 12) || !strncmp(*e, "LC_ALL=", 7)) fprintf(stderr, "card_fakeclient: env %s\n", *e);
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);
  alarm(120);
  const char *sock = getenv("TINYNV_SOCKET");
  if (!sock || !*sock) { fprintf(stderr, "card_fakeclient: TINYNV_SOCKET is not set\n"); return 2; }
  // what libtinynv prints, word for word, when tg_watch finds its watchdog turned off (pci_tinygpu.c:630); the script
  // gates the kill on this line. Printed only when all three safety switches the script sets are set as it sets them.
  if (env_is("TINYNV_WATCHDOG", "0") && env_is("TINYNV_EMERGENCY_BM", "0") && getenv("TINYNV_BMCLEAR_HELPER"))
    fprintf(stderr, "libtinynv: TINYNV_WATCHDOG=0: no watchdog; a kill of this process or of the server leaves bus mastering as it is\n");
  else
    fprintf(stderr, "card_fakeclient: macuda's safety switches are NOT all off (TINYNV_WATCHDOG, TINYNV_EMERGENCY_BM, TINYNV_BMCLEAR_HELPER)\n");
  int fd = tgc_connect_wait(sock, 3000);
  if (fd < 0) { fprintf(stderr, "card_fakeclient: no server on %s\n", sock); return 1; }
  if (!strcmp(mode, "dma-pair")) {
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) { perror("card_fakeclient: socketpair"); return 1; }
    fprintf(stderr, "card_fakeclient: holding a socketpair (fds %d, %d)\n", sp[0], sp[1]);
  }
  if (!strcmp(mode, "dma-server") || !strcmp(mode, "dma-sink")) {
    int dg = !strcmp(mode, "dma-sink");
    const char *srv = getenv(dg ? "CARD_FAKE_SINK" : "CARD_FAKE_SERVER");
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int x = socket(AF_UNIX, dg ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (!srv || strlen(srv) >= sizeof(a.sun_path) || x < 0) { fprintf(stderr, "card_fakeclient: %s needs its socket path\n", mode); return 2; }
    memcpy(a.sun_path, srv, strlen(srv) + 1);
    if (connect(x, (struct sockaddr *)&a, sizeof(a))) { perror("card_fakeclient: connect to the server"); return 1; }
    fprintf(stderr, "card_fakeclient: also connected straight to %s (fd %d)\n", srv, x);
  }
  tg_resp_t r;
  if (tgc_rpc(fd, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL)) { fprintf(stderr, "card_fakeclient: CFG_READ failed\n"); return 1; }
  uint64_t cmd = r.resp0;
  fprintf(stderr, "card_fakeclient: PCI_COMMAND 0x%04llx at open\n", (unsigned long long)cmd);
  if (!strcmp(mode, "exit-early")) { fprintf(stderr, "card_fakeclient: exit-early: leaving by itself\n"); return 3; }
  if (tgc_rpc(fd, CMD_MAP_BAR, 0, 0, 0, 0, NULL, 0, &r, NULL, 0, NULL, NULL)) { fprintf(stderr, "card_fakeclient: MAP_BAR failed\n"); return 1; }
  int early = !strcmp(mode, "early"), nobm = !strcmp(mode, "finish-nobm"), fin = nobm || !strcmp(mode, "finish");
  if (!early) {
    int dfd = -1;
    if (tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 20, 0, 0, NULL, 0, &r, NULL, 0, NULL, &dfd) || dfd < 0) {
      fprintf(stderr, "card_fakeclient: MAP_SYSMEM_FD failed\n");
      return 1;
    }
    if (!nobm && (tgc_rpc(fd, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, cmd | TG_PCI_COMMAND_MASTER, NULL, 0, &r, NULL, 0, NULL, NULL) ||
        tgc_rpc(fd, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL))) {
      fprintf(stderr, "card_fakeclient: turning bus mastering on failed\n");
      return 1;
    }
    if (!nobm) fprintf(stderr, "card_fakeclient: bus master on, PCI_COMMAND 0x%04llx\n", (unsigned long long)r.resp0);
  }
  printf("card_fakeclient: running (%s)\n", early ? "reads only, bus mastering never turned on" : "bus master on, posted writes");
  static uint8_t page[4096];
  for (unsigned long i = 0; !fin || i < 200; i++) {
    uint32_t v = 0;
    if (!early) {
      memset(page, (int)(i & 0xff), sizeof(page));
      for (int k = 0; k < 16; k++)
        if (tgc_post(fd, CMD_MMIO_WRITE, 0, ((i * 16 + (unsigned long)k) % 256) * sizeof(page), page, sizeof(page))) {
          fprintf(stderr, "card_fakeclient: posted write failed\n");
          return 1;
        }
    }
    if (tgc_rpc(fd, CMD_MMIO_READ, 0, 0, 4, 0, NULL, 0, &r, &v, 4, NULL, NULL)) { fprintf(stderr, "card_fakeclient: read failed\n"); return 1; }
    printf("batch %06lu: %s, word 0 = 0x%08x\n", i, early ? "one read" : "16 x 4096-byte posted writes and a read fence", v);
    usleep(2000);
  }
  // finish: a clean teardown, as a client that ends by itself does it - bus mastering off and read back, then exit 0
  if (!nobm && (tgc_rpc(fd, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, cmd & ~(uint64_t)TG_PCI_COMMAND_MASTER, NULL, 0, &r, NULL, 0, NULL, NULL) ||
                tgc_rpc(fd, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL))) {
    fprintf(stderr, "card_fakeclient: turning bus mastering off failed\n");
    return 1;
  }
  fprintf(stderr, "card_fakeclient: finished; PCI_COMMAND 0x%04llx at the end\n", (unsigned long long)r.resp0);
  return 0;
}
