// What icudad's hop costs, per op, against the mock: two mocks from the same binary, one reached directly and one
// through icudad, with every op run on both in alternation (direct, proxied, direct, ...) so drift in clock speed or
// load falls on both alike. Times are client-side wall time from the first byte sent to the last byte received.
//   usage: tgbench BUILD_DIR [scale]    (scale multiplies the iteration counts; default 1)
#include "../common/tgc.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define BURST 16
static uint8_t *g_buf, *g_data;

static void die(const char *m) { fprintf(stderr, "tgbench: %s\n", m); exit(1); }

static uint32_t rd32(int fd, uint32_t bar, uint64_t off) {
  tg_resp_t r; uint32_t v = 0;
  if (tgc_rpc(fd, CMD_MMIO_READ, bar, off, 4, 0, NULL, 0, &r, &v, 4, NULL, NULL)) die("mmio read failed");
  return v;
}

// one op, one timed run; returns ns
static uint64_t run_op(int op, int fd) {
  tg_resp_t r;
  uint64_t t0 = tgc_now_ns();
  switch (op) {
  case 0: if (tgc_rpc(fd, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL)) die("cfg read"); break;
  case 1: rd32(fd, 0, 0x110100); break;
  case 2: {   // the doorbell pattern: posted 4-byte writes, then one read whose reply says they all landed
    for (uint32_t i = 0; i < BURST; i++) { uint32_t v = i; if (tgc_post(fd, CMD_MMIO_WRITE, 0, 0xbb0000 + 4 * i, &v, 4)) die("post"); }
    rd32(fd, 0, 0xbb0000);
    break;
  }
  case 3: if (tgc_post(fd, CMD_MMIO_WRITE, 1, 0x100000, g_data, 4096)) die("post 4k"); rd32(fd, 0, 0x110100); break;
  case 4: if (tgc_rpc(fd, CMD_MMIO_READ, 1, 0x100000, 4096, 0, NULL, 0, &r, g_buf, 4096, NULL, NULL)) die("read 4k"); break;
  case 5: if (tgc_post(fd, CMD_MMIO_WRITE, 1, 0x400000, g_data, 1 << 20)) die("post 1m"); rd32(fd, 0, 0x110100); break;
  case 6: if (tgc_rpc(fd, CMD_MMIO_READ, 1, 0x400000, 1 << 20, 0, NULL, 0, &r, g_buf, 1 << 20, NULL, NULL)) die("read 1m"); break;
  case 7: {
    int sfd = -1;
    if (tgc_rpc(fd, CMD_MAP_SYSMEM_FD, 0, 64 << 10, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) || sfd < 0) die("map_sysmem_fd");
    uint64_t t1 = tgc_now_ns();
    // outside the timing: the fd is a working shared mapping, the server reads what we wrote through it
    uint8_t *va = mmap(NULL, r.resp0, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    close(sfd);
    if (va == MAP_FAILED) die("mmap of the fd");
    for (int i = 0; i < 256; i++) va[0x1000 + i] = (uint8_t)(i * 7 + r.resp1);
    uint8_t back[256];
    if (tgc_rpc(fd, CMD_SYSMEM_READ, (uint32_t)r.resp1, 0x1000, 256, 0, NULL, 0, &r, back, sizeof(back), NULL, NULL) ||
        memcmp(back, va + 0x1000, 256)) die("sysmem read-back through the fd mapping differs");
    munmap(va, 64 << 10);
    return t1 - t0;
  }
  }
  return tgc_now_ns() - t0;
}

static const char *NAMES[] = {"CFG_READ (sync)", "MMIO_READ 4 B (sync)", "16 posted MMIO_WRITE 4 B + 1 read",
                              "MMIO_WRITE 4 KB + read fence", "MMIO_READ 4 KB", "MMIO_WRITE 1 MB + read fence",
                              "MMIO_READ 1 MB", "MAP_SYSMEM_FD 64 KB"};
static const int ITERS[] = {20000, 20000, 5000, 5000, 5000, 300, 300, 100};

static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static double pct(uint64_t *v, int n, double p) { int i = (int)(p * (n - 1) + 0.5); return v[i] / 1000.0; }

int main(int argc, char **argv) {
  if (argc < 2) die("usage: tgbench BUILD_DIR [scale]");
  double scale = argc > 2 ? atof(argv[2]) : 1.0;
  signal(SIGPIPE, SIG_IGN);
  g_buf = malloc(1 << 20);
  g_data = malloc(1 << 20);
  for (int i = 0; i < (1 << 20); i++) g_data[i] = (uint8_t)(i * 131 + 7);

  char dir[256], a[300], b[300], p[300], mock[600], icudad[600], la[300], lb[300], lp[300];
  if (tgc_mkdtemp(dir, sizeof(dir))) die("mkdtemp");
  snprintf(a, sizeof(a), "%s/mock-direct.sock", dir);
  snprintf(b, sizeof(b), "%s/mock-behind.sock", dir);
  snprintf(p, sizeof(p), "%s/icudad.sock", dir);
  snprintf(la, sizeof(la), "%s/mock-direct.log", dir);
  snprintf(lb, sizeof(lb), "%s/mock-behind.log", dir);
  snprintf(lp, sizeof(lp), "%s/icudad.log", dir);
  snprintf(mock, sizeof(mock), "%s/mock_tg", argv[1]);
  snprintf(icudad, sizeof(icudad), "%s/icudad", argv[1]);
  tgc_proc_t pa = {0}, pb = {0}, pp = {0};
  if (tgc_spawn(&pa, la, (char *[]){mock, "--listen", a, NULL}) || tgc_spawn(&pb, lb, (char *[]){mock, "--listen", b, NULL}) ||
      tgc_wait_path(a, 3000) || tgc_wait_path(b, 3000)) die("mocks did not start");
  if (tgc_spawn(&pp, lp, (char *[]){icudad, "--listen", p, "--upstream", b, NULL}) || tgc_wait_path(p, 3000)) die("icudad did not start");
  int fd[2] = {tgc_connect_wait(a, 2000), tgc_connect_wait(p, 2000)};
  if (fd[0] < 0 || fd[1] < 0) die("connect");

  int sb = 0, rb = 0; socklen_t sl = sizeof(sb);
  getsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &sb, &sl); sl = sizeof(rb);
  getsockopt(fd[0], SOL_SOCKET, SO_RCVBUF, &rb, &sl);
  int maxsb = 0; size_t ml = sizeof(maxsb);
  sysctlbyname("kern.ipc.maxsockbuf", &maxsb, &ml, NULL, 0);
  printf("socket buffers: asked %d, got SO_SNDBUF %d, SO_RCVBUF %d (kern.ipc.maxsockbuf %d)\n", TG_SOCKBUF, sb, rb, maxsb);

  printf("\n| op | n | direct p50 / p99 / max (us) | via icudad p50 / p99 / max (us) | added p50 | added p99 |\n");
  printf("|---|---:|---:|---:|---:|---:|\n");
  for (int op = 0; op < 8; op++) {
    int n = (int)(ITERS[op] * (op == 7 ? 1.0 : scale));
    if (n < 10) n = 10;
    uint64_t *t[2] = {malloc(n * 8), malloc(n * 8)};
    for (int w = 0; w < (op == 7 ? 0 : op >= 5 ? 5 : 200); w++) for (int s = 0; s < 2; s++) run_op(op, fd[s]);   // warm-up
    for (int i = 0; i < n; i++) {
      int first = i & 1;   // alternate which path goes first
      t[first][i] = run_op(op, fd[first]);
      t[!first][i] = run_op(op, fd[!first]);
    }
    qsort(t[0], n, 8, cmp_u64);
    qsort(t[1], n, 8, cmp_u64);
    double d50 = pct(t[0], n, .5), d99 = pct(t[0], n, .99), p50 = pct(t[1], n, .5), p99 = pct(t[1], n, .99);
    printf("| %s | %d | %.1f / %.1f / %.1f | %.1f / %.1f / %.1f | %+.1f us (%+.0f%%) | %+.1f us (%+.0f%%) |\n", NAMES[op], n,
           d50, d99, t[0][n - 1] / 1000.0, p50, p99, t[1][n - 1] / 1000.0, p50 - d50, 100 * (p50 - d50) / d50, p99 - d99,
           100 * (p99 - d99) / d99);
    fflush(stdout);
    free(t[0]);
    free(t[1]);
  }
  close(fd[0]);
  close(fd[1]);
  tgc_stop(&pp);
  tgc_stop(&pa);
  tgc_stop(&pb);
  printf("\nlogs in %s\n", dir);
  return 0;
}
