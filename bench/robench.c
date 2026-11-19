// robench: the read-only measurement, one connection, reads only. Point it at the TinyGPU server's socket (direct)
// or at an icudad --readonly in front of it (proxied); the driver script, bench/real-readonly.sh, runs both.
//   usage: robench SOCKET [N] [K]     N synchronous ops of each kind (default 3000), K reads per pipelined batch (16)
//
// The sequence, and nothing else:
//   1  CFG_READ offset 4 size 2 (PCI_COMMAND). Bus master (bit 2) on: print it, exit 3, nothing more is sent.
//   2  MAP_BAR 0, unless memory decode (bit 1) is off: then no BAR is touched at all and the MMIO rows are skipped.
//   3  N timed CFG_READ offset 0 size 4 (vendor/device id), N timed MMIO_READ BAR0 offset 0 size 4 (NV_PMC_BOOT_0,
//      the chip id), and N timed batches of K MMIO_READ sent back to back, then their K replies taken.
//   4  CFG_READ offset 4 again; a value different from step 1: print it loudly, exit 4.
// Every request goes through ro_send, which refuses (exit 2) anything but those four exact reads: a second guard
// behind icudad --readonly. Each request is ONE 33-byte send: server.c reads a header with one recv (server.c:201).
// The real server's socket is connected to only with ICUDAD_REAL_READONLY_OK=1 (tg_real_readonly_ok).
//
// Output: key=value lines on stdout. Exit: 0 ok; 1 a transport error, an error status, or a read whose value
// changed; 2 usage or refused; 3 bus master on; 4 PCI_COMMAND changed; 5 no reply to the first read in 5 s (another
// client is connected to the server, or it is not serving; the queued request is then answered later, to a closed
// socket - so run nothing else against the server while this runs).
#include "../common/tgc.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define PCI_COMMAND_MEMORY 0x2
#define REPLY_TIMEOUT_S 5
#define WARMUP 100

// On a failure with requests still owed (a pipelined batch cut short), the socket is not just closed: server.c sends
// each owed reply with no SIGPIPE handling (server.c:81, :240), so a reply to a closed socket could kill it. Instead
// the sending side is shut and the replies are read until the server, having answered all, closes its end.
static int g_fd = -1;
static void die(int code, const char *m) {
  fprintf(stderr, "robench: %s\n", m);
  printf("result=error\n");
  fflush(stdout);
  if (g_fd >= 0 && code != 2) {
    char sink[4096];
    shutdown(g_fd, SHUT_WR);
    while (recv(g_fd, sink, sizeof(sink), 0) > 0) {}
  }
  exit(code);
}

// THE SECOND GUARD: only these four exact requests ever leave this process
static void ro_send(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1) {
  int ok = tg_cmd_readonly(cmd) &&
           ((cmd == CMD_CFG_READ && bar == 0 && ((a0 == 0 && a1 == 4) || (a0 == TG_PCI_COMMAND && a1 == 2))) ||
            (cmd == CMD_MAP_BAR && bar == 0 && a0 == 0 && a1 == 0) ||
            (cmd == CMD_MMIO_READ && bar == 0 && a0 == 0 && a1 == 4));
  if (!ok) {
    fprintf(stderr, "robench: REFUSING to send command %u (bar %u arg0 %#llx arg1 %#llx): not one of the four reads\n", cmd,
            bar, (unsigned long long)a0, (unsigned long long)a1);
    printf("result=refused\n");
    exit(2);
  }
  if (tgc_send_req(fd, cmd, bar, a0, a1, 0)) die(1, "send failed");
}

static char g_msg[TG_MAX_ERRMSG + 1];
// take one reply; a status-0 reply's tail lands in tail (cap bytes). Any failure ends the run.
static void take(int fd, uint8_t cmd, uint64_t a1, tg_resp_t *r, void *tail, size_t cap, int timeout_code) {
  size_t tl = 0;
  int rc = tgc_take(fd, cmd, a1, r, tail ? tail : g_msg, tail ? cap : TG_MAX_ERRMSG, &tl);
  if (rc < 0) {
    if (timeout_code && (errno == EAGAIN || errno == EWOULDBLOCK)) die(timeout_code, "no reply in 5 s: is another client connected to the server?");
    die(1, "connection lost");
  }
  if (rc == 1) {
    if (!tail && tl <= TG_MAX_ERRMSG) { g_msg[tl] = 0; fprintf(stderr, "robench: server says: %s\n", g_msg); }
    fprintf(stderr, "robench: command %u got status %u\n", cmd, r->status);
    die(1, "error status");
  }
}

static uint64_t cfg_read(int fd, uint64_t off, uint64_t size, int timeout_code) {
  tg_resp_t r;
  ro_send(fd, CMD_CFG_READ, 0, off, size);
  take(fd, CMD_CFG_READ, size, &r, NULL, 0, timeout_code);
  return r.resp0;
}
static uint32_t boot0(int fd) {
  tg_resp_t r;
  uint32_t v = 0;
  ro_send(fd, CMD_MMIO_READ, 0, 0, 4);
  take(fd, CMD_MMIO_READ, 4, &r, &v, 4, 0);
  return v;
}

static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static double pct(uint64_t *v, int n, double p) { int i = (int)(p * (n - 1) + 0.5); return v[i] / 1000.0; }
static void report(const char *op, int k, uint64_t *t, int n) {
  qsort(t, (size_t)n, sizeof(*t), cmp_u64);
  printf("op=%s", op);
  if (k) printf(" k=%d", k);
  printf(" n=%d p50_us=%.2f p99_us=%.2f max_us=%.2f\n", n, pct(t, n, .5), pct(t, n, .99), t[n - 1] / 1000.0);
  fflush(stdout);
}

int main(int argc, char **argv) {
  if (argc < 2 || argc > 4) die(2, "usage: robench SOCKET [N] [K]");
  const char *path = argv[1];
  int n = argc > 2 ? atoi(argv[2]) : 3000, k = argc > 3 ? atoi(argv[3]) : 16;
  if (n < 1 || n > 10000000 || k < 1 || k > 256) die(2, "N must be 1..10000000 and K 1..256");
  signal(SIGPIPE, SIG_IGN);

  int real = tg_is_real_socket(path);
  if (real && !tg_real_readonly_ok(1)) {
    fprintf(stderr, "robench: refusing %s: the real TinyGPU server's socket needs " TG_REAL_READONLY_ENV "=1\n", path);
    printf("result=refused\n");
    return 2;
  }
  struct stat st;
  for (int waited = 0; stat(path, &st); waited += 10) {
    if (waited >= 3000) die(1, "no socket there");
    usleep(10000);
  }
  int fd = real ? tg_connect_unguarded(path) : tg_connect(path);
  if (fd < 0) die(1, "connect failed");
  g_fd = fd;
  struct timeval tv = {.tv_sec = REPLY_TIMEOUT_S};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  printf("socket=%s real=%d n=%d k=%d\n", path, real, n, k);

  // 1: bus mastering must be off, or nothing else happens
  uint64_t cmd0 = cfg_read(fd, TG_PCI_COMMAND, 2, 5);
  printf("pci_command_before=%#06llx\n", (unsigned long long)cmd0);
  fflush(stdout);
  if (cmd0 & TG_PCI_COMMAND_MASTER) {
    fprintf(stderr, "robench: BUS MASTER IS ON (PCI_COMMAND %#06llx); stopping, nothing else sent\n", (unsigned long long)cmd0);
    printf("result=bus_master_on\n");
    return 3;
  }
  int mem = (cmd0 & PCI_COMMAND_MEMORY) != 0;

  uint64_t *t = malloc((size_t)n * sizeof(uint64_t));
  if (!t) die(1, "out of memory");

  // 2: map BAR0 (no device write: see tg_cmd_readonly in common/tg.h)
  uint32_t chip = 0;
  if (mem) {
    tg_resp_t r;
    ro_send(fd, CMD_MAP_BAR, 0, 0, 0);
    take(fd, CMD_MAP_BAR, 0, &r, NULL, 0, 0);
    printf("bar0_size=%#llx\n", (unsigned long long)r.resp1);
    chip = boot0(fd);
    printf("chip_id=%#010x\n", chip);
  } else {
    printf("mmio=skipped reason=memory_decode_off\n");
  }

  // 3: the timed reads; every value read must equal the first
  uint64_t id = cfg_read(fd, 0, 4, 0);
  printf("vendor_device=%#010llx\n", (unsigned long long)id);
  for (int i = 0; i < WARMUP; i++) if (cfg_read(fd, 0, 4, 0) != id) die(1, "vendor/device id changed");
  for (int i = 0; i < n; i++) {
    uint64_t t0 = tgc_now_ns();
    uint64_t v = cfg_read(fd, 0, 4, 0);
    t[i] = tgc_now_ns() - t0;
    if (v != id) die(1, "vendor/device id changed");
  }
  report("cfg_read_sync", 0, t, n);
  if (mem) {
    for (int i = 0; i < WARMUP; i++) if (boot0(fd) != chip) die(1, "chip id changed");
    for (int i = 0; i < n; i++) {
      uint64_t t0 = tgc_now_ns();
      uint32_t v = boot0(fd);
      t[i] = tgc_now_ns() - t0;
      if (v != chip) die(1, "chip id changed");
    }
    report("mmio_read_sync", 0, t, n);
    for (int i = -WARMUP / 10; i < n; i++) {
      uint64_t t0 = tgc_now_ns();
      for (int j = 0; j < k; j++) ro_send(fd, CMD_MMIO_READ, 0, 0, 4);
      for (int j = 0; j < k; j++) {
        tg_resp_t r;
        uint32_t v = 0;
        take(fd, CMD_MMIO_READ, 4, &r, &v, 4, 0);
        if (v != chip) die(1, "chip id changed");
      }
      if (i >= 0) t[i] = tgc_now_ns() - t0;
    }
    report("mmio_read_pipelined", k, t, n);
  }

  // 4: PCI_COMMAND must read as it did at the start
  uint64_t cmd1 = cfg_read(fd, TG_PCI_COMMAND, 2, 0);
  printf("pci_command_after=%#06llx\n", (unsigned long long)cmd1);
  if (cmd1 != cmd0) {
    fprintf(stderr, "robench: !!!!! PCI_COMMAND CHANGED: %#06llx at the start, %#06llx now !!!!!\n", (unsigned long long)cmd0,
            (unsigned long long)cmd1);
    printf("result=pci_command_changed\n");
    return 4;
  }
  printf("result=ok\n");
  close(fd);
  free(t);
  return 0;
}
