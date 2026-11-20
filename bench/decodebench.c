// What icudad's hop costs a decode-shaped stream, against the mock. Per "token", the shape libicuda's exec puts on the
// socket: BATCHES batches, each announced the way submit.c raw_ring_send/raw_ring_complete announce one when
// announcements are synchronous (the default): the batch's command bytes (a posted MMIO_WRITE to BAR1, the command
// arena being in video memory), its ring entry (8 bytes) and write pointer (4 bytes), the write pointer read back as
// the fence (one round trip), then the doorbell (4 bytes, BAR0). 10 is an upper bound for a llama decode token: graph
// replay announces a token's compute chains with one fence read (exec/graph.c), and the card logs bound the answered
// requests per token below about 9. Between batches the client spins HOST_US (building the next one); after the token
// it spins GAP_US (the GPU running, the host polling a semaphore in host memory, timeline.c: no socket traffic). The
// spins let icudad's threads go to sleep between requests, as they do on the card; a back-to-back loop (tgbench) never
// does. Optionally SPIN default-QoS threads busy-loop for the whole run, standing in for llama-bench's CPU threadpool
// (-t defaults to the performance-core count, --poll 50).
// Direct and through icudad alternate token by token, against two mocks of the same binary. Times are client-side
// wall time of the transport work only (the spins are not counted). The means are what a decode pays; on a loaded
// machine they are dominated by multi-millisecond stalls that hit both paths, so the counts of slow round trips (over
// 100 us, over 1 ms) are printed too.
//   usage: decodebench BUILD_DIR [tokens=400] [spinners=0] [gap_us=2000]
// icudad inherits the environment, so ICUDAD_* knobs (ICUDAD_STATS=1) apply to it; its log is in the printed directory.
#include "../common/tgc.h"
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BATCHES 10
#define HOST_US 20
static const size_t CMD_BYTES[BATCHES] = {16384, 1024, 1024, 16384, 1024, 1024, 16384, 1024, 1024, 1024};
static uint8_t g_data[16384];
static atomic_int g_stop;

static void die(const char *m) { fprintf(stderr, "decodebench: %s\n", m); exit(1); }
static void spin_us(uint64_t us) { uint64_t t = tgc_now_ns() + us * 1000; while (tgc_now_ns() < t) {} }
static void *spinner(void *a) {
  (void)a;
  volatile uint64_t x = 0;
  while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) x++;
  return NULL;
}

// one token on fd; returns the transport time in ns and adds each round trip's time to rtt[]
static uint64_t token(int fd, uint64_t *rtt) {
  uint64_t total = 0;
  for (int b = 0; b < BATCHES; b++) {
    uint64_t t0 = tgc_now_ns();
    uint32_t v = (uint32_t)b;
    uint64_t ring = 0x1000ull | b;
    if (tgc_post(fd, CMD_MMIO_WRITE, 1, 0x200000 + (uint64_t)b * 0x4000, g_data, CMD_BYTES[b]) ||
        tgc_post(fd, CMD_MMIO_WRITE, 1, 0x100000 + (uint64_t)b * 8, &ring, 8) || tgc_post(fd, CMD_MMIO_WRITE, 1, 0x10008c, &v, 4))
      die("post");
    uint64_t t1 = tgc_now_ns();
    tg_resp_t r;
    uint32_t got = 0;
    if (tgc_rpc(fd, CMD_MMIO_READ, 1, 0x10008c, 4, 0, NULL, 0, &r, &got, 4, NULL, NULL) || got != v) die("fence read");
    uint64_t t2 = tgc_now_ns();
    if (tgc_post(fd, CMD_MMIO_WRITE, 0, 0xbb0090, &v, 4)) die("doorbell");
    uint64_t t3 = tgc_now_ns();
    rtt[b] = t2 - t1;
    total += t3 - t0;
    spin_us(HOST_US);
  }
  return total;
}

static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static double pct(const uint64_t *v, size_t n, double p) { return v[(size_t)(p * (double)(n - 1) + 0.5)] / 1000.0; }
static double mean(const uint64_t *v, size_t n) { double s = 0; for (size_t i = 0; i < n; i++) s += (double)v[i]; return s / (double)n / 1000.0; }

int main(int argc, char **argv) {
  if (argc < 2) die("usage: decodebench BUILD_DIR [tokens=400] [spinners=0] [gap_us=2000]");
  int tokens = argc > 2 ? atoi(argv[2]) : 400, nspin = argc > 3 ? atoi(argv[3]) : 0, gap = argc > 4 ? atoi(argv[4]) : 2000;
  if (tokens < 10 || nspin < 0 || nspin > 64 || gap < 0) die("bad arguments");
  signal(SIGPIPE, SIG_IGN);
  for (size_t i = 0; i < sizeof(g_data); i++) g_data[i] = (uint8_t)(i * 131 + 7);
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
  pthread_t th[64];
  for (int i = 0; i < nspin; i++) if (pthread_create(&th[i], NULL, spinner, NULL)) die("pthread_create");

  uint64_t *tok[2] = {malloc(sizeof(uint64_t) * (size_t)tokens), malloc(sizeof(uint64_t) * (size_t)tokens)};
  uint64_t *rtt[2] = {malloc(sizeof(uint64_t) * (size_t)tokens * BATCHES), malloc(sizeof(uint64_t) * (size_t)tokens * BATCHES)};
  if (!tok[0] || !tok[1] || !rtt[0] || !rtt[1]) die("out of memory");
  uint64_t warm[BATCHES];
  for (int w = 0; w < 20; w++) for (int s = 0; s < 2; s++) token(fd[s], warm);
  for (int i = 0; i < tokens; i++) {
    int first = i & 1;
    for (int k = 0; k < 2; k++) {
      int s = k ? !first : first;
      tok[s][i] = token(fd[s], rtt[s] + (size_t)i * BATCHES);
      spin_us((uint64_t)gap);
    }
  }
  atomic_store(&g_stop, 1);
  for (int i = 0; i < nspin; i++) pthread_join(th[i], NULL);
  const char *name[2] = {"direct", "via icudad"};
  double tm[2], rm[2];
  printf("decodebench: %d tokens, %d batches (round trips) a token, %d spinner threads, %d us gap\n", tokens, BATCHES, nspin, gap);
  printf("| path | token mean (us) | token p50 / p99 | fence round trip mean | p50 / p99 / max | > 100 us | > 1 ms |\n|---|---:|---:|---:|---:|---:|---:|\n");
  for (int s = 0; s < 2; s++) {
    size_t nr = (size_t)tokens * BATCHES;
    tm[s] = mean(tok[s], (size_t)tokens);
    rm[s] = mean(rtt[s], nr);
    qsort(tok[s], (size_t)tokens, 8, cmp_u64);
    qsort(rtt[s], nr, 8, cmp_u64);
    size_t over100 = 0, over1m = 0;
    for (size_t k = 0; k < nr; k++) over100 += rtt[s][k] > 100000, over1m += rtt[s][k] > 1000000;
    printf("| %s | %.1f | %.1f / %.1f | %.1f | %.1f / %.1f / %.1f | %zu | %zu |\n", name[s], tm[s], pct(tok[s], (size_t)tokens, .5),
           pct(tok[s], (size_t)tokens, .99), rm[s], pct(rtt[s], nr, .5), pct(rtt[s], nr, .99), rtt[s][nr - 1] / 1000.0, over100, over1m);
  }
  printf("added per token: %+.1f us (mean); per fence round trip: %+.1f us (mean)\n", tm[1] - tm[0], rm[1] - rm[0]);
  close(fd[0]);
  close(fd[1]);
  tgc_stop(&pp);
  tgc_stop(&pa);
  tgc_stop(&pb);
  printf("logs in %s\n", dir);
  return 0;
}
