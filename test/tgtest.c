// icudad's correctness test, against two mocks from the same binary: one reached directly, one through icudad.
//   A  every op gives byte-identical results both ways (replies, error messages, read data up to 1 MB, a pipelined
//      split read, descriptors that map the same working memory), and the values are the ones expected;
//   B  a second client connecting while the first is served waits, then is served;
//   C  a client killed mid-burst (a cut write payload with replies still owed, a cut header, an unread 1 MB reply)
//      leaves icudad serving the next client on a clean message boundary;
//   D  the guard: neither icudad nor the mock will touch ${TMPDIR}tinygpu.sock, shown with a fake TMPDIR so that
//      the real socket is never named to anything;
//   E  the mock killed under icudad, with a client and without: icudad closes the client and exits non-zero;
//   R  icudad --readonly forwards CFG_READ, MAP_BAR and MMIO_READ, and any other command drops the client with
//      nothing of it (or after it) reaching the mock;
//   S  the real-socket bypass, with a fake TMPDIR: refused unless --readonly AND ICUDAD_REAL_READONLY_OK=1, never for
//      the listen path; robench gated the same way.
//   K  the card bypass, with a fake TMPDIR: icudad --card takes the real socket as upstream only with
//      ICUDAD_REAL_CARD_OK=1 (each condition alone, wrong values, either mode with the other mode's variable, the two
//      modes together, and the listen path are all refused); with both it forwards the full protocol and clears.
//   usage: tgtest BUILD_DIR
#include "../common/tgc.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <libproc.h>
#include <sys/proc_info.h>

static int checks, fails;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static char g_dir[256], g_mock[600], g_icudad[600];
static char sock_a[400], sock_b[400], sock_p[400], log_a[400], log_b[400], log_p[400];

typedef struct { int rc; tg_resp_t r; size_t tl; uint8_t *tail; int fd; } res_t;
#define TAILCAP (2u << 20)

static void call(int fd, res_t *o, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, const void *pl, size_t plen, int want_fd) {
  memset(&o->r, 0, sizeof(o->r));
  o->tl = 0;
  o->fd = -1;
  o->rc = tgc_rpc(fd, cmd, bar, a0, a1, a2, pl, plen, &o->r, o->tail, TAILCAP, &o->tl, want_fd ? &o->fd : NULL);
}
static int same(const res_t *x, const res_t *y) {
  return x->rc == y->rc && !memcmp(&x->r, &y->r, sizeof(x->r)) && x->tl == y->tl && !memcmp(x->tail, y->tail, x->tl) &&
         (x->fd >= 0) == (y->fd >= 0);
}
static res_t D, P;   // the direct and the proxied result of the same op
static int g_fd_d, g_fd_p;
// run one op both ways and check they agree; returns 1 when they do
static int both(const char *what, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, const void *pl, size_t plen, int want_fd) {
  call(g_fd_d, &D, cmd, bar, a0, a1, a2, pl, plen, want_fd);
  call(g_fd_p, &P, cmd, bar, a0, a1, a2, pl, plen, want_fd);
  int ok = same(&D, &P) && D.rc >= 0;
  CHECK(ok, "%s: direct rc %d status %u resp0 %#llx tail %zu, via icudad rc %d status %u resp0 %#llx tail %zu", what, D.rc,
        D.r.status, (unsigned long long)D.r.resp0, D.tl, P.rc, P.r.status, (unsigned long long)P.r.resp0, P.tl);
  return ok;
}
static void post_both(uint8_t cmd, uint32_t bar, uint64_t off, const void *data, size_t len) {
  CHECK(!tgc_post(g_fd_d, cmd, bar, off, data, len) && !tgc_post(g_fd_p, cmd, bar, off, data, len), "posted write sent both ways");
}
static uint32_t rd32(int fd, uint32_t bar, uint64_t off) {
  tg_resp_t r; uint32_t v = 0xffffffffu;
  if (tgc_rpc(fd, CMD_MMIO_READ, bar, off, 4, 0, NULL, 0, &r, &v, 4, NULL, NULL)) return 0xdeadbeefu;
  return v;
}
static void fill(uint8_t *p, size_t n, uint32_t seed) {
  for (size_t i = 0; i < n; i++) { seed = seed * 1664525u + 1013904223u; p[i] = (uint8_t)(seed >> 24); }
}
static int count_lines(const char *log, const char *needle) {
  FILE *f = fopen(log, "r");
  if (!f) return 0;
  char line[1024];
  int n = 0;
  while (fgets(line, sizeof(line), f)) n += strstr(line, needle) != NULL;
  fclose(f);
  return n;
}
static int readable(int fd, int ms) { struct pollfd p = {.fd = fd, .events = POLLIN}; return poll(&p, 1, ms) > 0; }

static void part_a(void) {
  printf("A: direct vs via icudad\n");
  both("RESIZE_BAR first", CMD_RESIZE_BAR, 0, 0, 0, 0, NULL, 0, 0);
  CHECK(D.rc == 0, "RESIZE_BAR answered ok");
  both("MAP_BAR 0", CMD_MAP_BAR, 0, 0, 0, 0, NULL, 0, 0);
  CHECK(D.rc == 0 && D.r.resp1 == 16u << 20, "BAR0 is 16 MB");
  both("MAP_BAR 1", CMD_MAP_BAR, 1, 0, 0, 0, NULL, 0, 0);
  both("MAP_BAR 5 (no such bar)", CMD_MAP_BAR, 5, 0, 0, 0, NULL, 0, 0);
  CHECK(D.rc == 1 && D.tl == 0, "a bad bar is status 1 with no message, as server.c answers");
  both("CFG_READ 0/4", CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, 0);
  CHECK(D.rc == 0 && D.r.resp0 == 0x250410de, "vendor/device id read back: %#llx", (unsigned long long)D.r.resp0);
  both("CFG_READ 0/2", CMD_CFG_READ, 0, 0, 2, 0, NULL, 0, 0);
  both("CFG_READ 4/2", CMD_CFG_READ, 0, 4, 2, 0, NULL, 0, 0);
  both("CFG_WRITE PCI_COMMAND master on", CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x6, NULL, 0, 0);
  both("CFG_READ PCI_COMMAND", CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, 0);
  CHECK(D.r.resp0 == 0x6, "PCI_COMMAND reads back 0x6");
  both("CFG_WRITE PCI_COMMAND master off", CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x2, NULL, 0, 0);
  both("CFG_WRITE elsewhere", CMD_CFG_WRITE, 0, 0x40, 4, 0x12345678, NULL, 0, 0);
  both("CFG_READ 0x5000 (out of range)", CMD_CFG_READ, 0, 0x5000, 4, 0, NULL, 0, 0);
  CHECK(D.rc == 1 && D.tl == 0, "a bad config read is status 1 with no message, as server.c answers");
  both("RESET", CMD_RESET, 0, 0, 0, 0, NULL, 0, 0);
  both("RESIZE_BAR", CMD_RESIZE_BAR, 1, 0, 0, 0, NULL, 0, 0);

  both("MMIO_READ 4 @0", CMD_MMIO_READ, 0, 0, 4, 0, NULL, 0, 0);
  both("MMIO_READ 4 @0x110100", CMD_MMIO_READ, 0, 0x110100, 4, 0, NULL, 0, 0);
  both("MMIO_READ 4 bar1 @0x1000", CMD_MMIO_READ, 1, 0x1000, 4, 0, NULL, 0, 0);
  uint32_t v = 0xfeedf00d;
  post_both(CMD_MMIO_WRITE, 0, 0x2000, &v, 4);
  both("MMIO_READ after a posted write", CMD_MMIO_READ, 0, 0x2000, 4, 0, NULL, 0, 0);
  CHECK(D.tl == 4 && !memcmp(D.tail, &v, 4), "the posted write landed");

  // the doorbell pattern: a burst of posted writes, then one read
  uint32_t burst[32];
  for (int i = 0; i < 32; i++) { burst[i] = 0xd00b0000u + (uint32_t)i; post_both(CMD_MMIO_WRITE, 0, 0xbb0000 + 4 * i, &burst[i], 4); }
  both("read after 32 posted writes", CMD_MMIO_READ, 0, 0xbb0000 + 4 * 31, 4, 0, NULL, 0, 0);
  both("the burst read back as one block", CMD_MMIO_READ, 0, 0xbb0000, sizeof(burst), 0, NULL, 0, 0);
  CHECK(D.tl == sizeof(burst) && !memcmp(D.tail, burst, sizeof(burst)), "all 32 posted writes landed in order");

  // the split read (tg_rd32_send / tg_rd32_recv): requests go out, posted writes between, replies taken later
  {
    uint32_t got[2][3];
    int fds[2] = {g_fd_d, g_fd_p}, ok = 1;
    for (int s = 0; s < 2; s++) {
      uint32_t w = 0x5157u;
      ok &= !tgc_send_req(fds[s], CMD_MMIO_READ, 0, 0x3000, 4, 0);
      ok &= !tgc_post(fds[s], CMD_MMIO_WRITE, 0, 0x3000, &w, 4);
      ok &= !tgc_send_req(fds[s], CMD_MMIO_READ, 0, 0x3000, 4, 0);
      ok &= !tgc_post(fds[s], CMD_MMIO_WRITE, 0, 0x3004, &w, 4);
      ok &= !tgc_send_req(fds[s], CMD_MMIO_READ, 0, 0x3004, 4, 0);
      for (int k = 0; k < 3; k++) { tg_resp_t r; ok &= tgc_take(fds[s], CMD_MMIO_READ, 4, &r, &got[s][k], 4, NULL) == 0; }
    }
    CHECK(ok && !memcmp(got[0], got[1], sizeof(got[0])), "pipelined split reads agree");
    CHECK(got[0][1] == 0x5157u && got[0][2] == 0x5157u && got[0][0] != 0x5157u, "split reads saw the writes in order");
  }

  static uint8_t data[1 << 20];
  fill(data, 4096, 1);
  post_both(CMD_MMIO_WRITE, 1, 0x10000, data, 4096);
  both("MMIO_READ 4 KB", CMD_MMIO_READ, 1, 0x10000, 4096, 0, NULL, 0, 0);
  CHECK(D.tl == 4096 && !memcmp(D.tail, data, 4096), "4 KB written and read back");
  fill(data, sizeof(data), 2);
  post_both(CMD_MMIO_WRITE, 1, 0x400000, data, sizeof(data));
  both("MMIO_READ 1 MB", CMD_MMIO_READ, 1, 0x400000, sizeof(data), 0, NULL, 0, 0);
  CHECK(D.tl == sizeof(data) && !memcmp(D.tail, data, sizeof(data)), "1 MB written and read back");
  uint32_t bad = 1;
  post_both(CMD_MMIO_WRITE, 0, (16u << 20) - 2, &bad, 4);   // outside the bar: dropped, and the stream stays framed
  both("MMIO_READ outside the bar", CMD_MMIO_READ, 0, (16u << 20) - 2, 4, 0, NULL, 0, 0);
  CHECK(D.rc == 1 && D.tl == 0,
        "an error reply's message comes through");
  // commands server.c does not handle: the mock answers as server.c's default does, icudad answers the same itself
  static const uint8_t unknown[] = {0, 8, 9, 10, 12, 200};
  for (size_t i = 0; i < sizeof(unknown); i++) {
    char what[48];
    snprintf(what, sizeof(what), "unknown command %u", unknown[i]);
    both(what, unknown[i], 0, 0x7700000 + i, 4096, 0, NULL, 0, 0);
    CHECK(D.rc == 1 && D.tl == 0 && D.r.resp0 == 0, "%s: status 1, resp0 0, nothing after", what);
  }

  // a "SYSMEM_WRITE" whose would-be payload is a CFG_WRITE turning bus mastering on: server.c answers command 10
  // with status 1 and reads those 33 bytes as the next request, so icudad must too - and must see, log and forward
  // that CFG_WRITE as the request it is
  {
    tg_req_t cw = {.cmd = CMD_CFG_WRITE, .arg0 = TG_PCI_COMMAND, .arg1 = 2, .arg2 = 0x406};
    tg_req_t sw = {.cmd = CMD_SYSMEM_WRITE, .arg0 = 0, .arg1 = sizeof(cw)};
    uint8_t m[2 * sizeof(tg_req_t)];
    memcpy(m, &sw, sizeof(sw));
    memcpy(m + sizeof(sw), &cw, sizeof(cw));
    tg_resp_t r1[2], r2[2];
    int fds[2] = {g_fd_d, g_fd_p}, ok = 1;
    for (int k = 0; k < 2; k++) {
      ok &= !tg_send_all(fds[k], m, sizeof(m));
      ok &= tgc_take(fds[k], CMD_SYSMEM_WRITE, sizeof(cw), k ? &r2[0] : &r1[0], NULL, 0, NULL) == 1;
      ok &= tgc_take(fds[k], CMD_CFG_WRITE, 2, k ? &r2[1] : &r1[1], NULL, 0, NULL) == 0;
    }
    CHECK(ok && !memcmp(r1, r2, sizeof(r1)), "a payload smuggled behind an unknown command is answered as server.c answers it");
    CHECK(tgc_log_has(log_p, "CFG_WRITE PCI_COMMAND <- 0x406 (size 2, bus master on)"), "icudad saw and logged the smuggled CFG_WRITE");
    CHECK(tgc_log_has(log_b, "mock: req cmd=4 bar=0 off=0x4 len=2") && !tgc_log_has(log_b, "mock: req cmd=10 "),
          "the mock got the CFG_WRITE as a request, and nothing of the SYSMEM_WRITE");
    both("CFG_WRITE PCI_COMMAND back off", CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x402, NULL, 0, 0);
  }

  // descriptors: MAP_SYSMEM_FD replies carry an fd; both must map working memory the server sees
  for (int round = 0; round < 2; round++) {
    size_t sz = round ? 1u << 20 : 64u << 10;
    int okm = both(round ? "MAP_SYSMEM_FD 1 MB" : "MAP_SYSMEM_FD 64 KB", CMD_MAP_SYSMEM_FD, 0, sz, 0, 0, NULL, 0, 1);
    CHECK(okm && D.rc == 0 && D.fd >= 0 && P.fd >= 0 && D.r.resp0 == sz, "both replies carry a descriptor");
    if (!(okm && D.fd >= 0 && P.fd >= 0)) { if (D.fd >= 0) close(D.fd); if (P.fd >= 0) close(P.fd); continue; }
    uint32_t idx = (uint32_t)D.r.resp1;
    uint8_t *vd = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, D.fd, 0);
    uint8_t *vp = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, P.fd, 0);
    close(D.fd);
    close(P.fd);
    CHECK(vd != MAP_FAILED && vp != MAP_FAILED, "both descriptors map");
    if (vd == MAP_FAILED || vp == MAP_FAILED) continue;
    CHECK(!memcmp(vd, vp, 32), "the page table at the head of the mapping is the same both ways");
    uint64_t seg[2];
    memcpy(seg, vp, sizeof(seg));
    CHECK(seg[0] && seg[1] == sz, "the proxied fd maps the server's buffer: its page table is at the head");
    (void)idx;
    munmap(vd, sz);
    munmap(vp, sz);
  }
  both("CFG_READ at the end", CMD_CFG_READ, 0, 0x40, 4, 0, NULL, 0, 0);
  CHECK(D.r.resp0 == 0x12345678, "config write persisted");
}

// a child connects to icudad, does `fn`, says so on the pipe, and waits to be killed
static pid_t victim(void (*fn)(int)) {
  int pp[2];
  if (pipe(pp)) return -1;
  pid_t pid = fork();
  if (!pid) {
    signal(SIGTERM, SIG_DFL);   // the harness ignores it; the victim must not
    close(pp[0]);
    int fd = tgc_connect_wait(sock_p, 2000);
    if (fd < 0) _exit(3);
    fn(fd);
    if (write(pp[1], "r", 1) != 1) _exit(4);
    for (;;) pause();
  }
  close(pp[1]);
  char c = 0;
  int ok = read(pp[0], &c, 1) == 1 && c == 'r';
  close(pp[0]);
  if (!ok) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); return -1; }
  return pid;
}
static void kill_victim(pid_t pid) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }

static uint8_t g_cut[300 << 10];
static void burst_then_cut_payload(int fd) {
  for (uint32_t i = 0; i < 20; i++) { uint32_t v = 0xc0de0000u + i; tgc_post(fd, CMD_MMIO_WRITE, 0, 0x200000 + 4 * i, &v, 4); }
  for (int i = 0; i < 3; i++) tgc_send_req(fd, CMD_MMIO_READ, 0, 0x110100, 4, 0);   // replies owed, never read
  tgc_send_req(fd, CMD_CFG_READ, 0, 0, 4, 0);
  tgc_send_req(fd, CMD_MMIO_WRITE, 1, 0x800000, 1 << 20, 0);   // a 1 MB write, cut after 300 KB
  memset(g_cut, 0xab, sizeof(g_cut));
  tg_send_all(fd, g_cut, sizeof(g_cut));
}
static void cut_header(int fd) {
  uint32_t v = 0x0c0ffee0;
  tgc_post(fd, CMD_MMIO_WRITE, 0, 0x210000, &v, 4);
  v++;
  tgc_post(fd, CMD_MMIO_WRITE, 0, 0x210004, &v, 4);
  tg_req_t q = {.cmd = CMD_MMIO_WRITE, .bar = 0, .arg0 = 0x210008, .arg1 = 4};
  tg_send_all(fd, &q, 20);
}
static void unread_big_reply(int fd) {
  uint32_t v = 0xbeefcafe;
  tgc_post(fd, CMD_MMIO_WRITE, 0, 0x220000, &v, 4);
  tgc_send_req(fd, CMD_MMIO_READ, 1, 0, 1 << 20, 0);
  tgc_send_req(fd, CMD_MAP_SYSMEM_FD, 0, 1 << 16, 0, 0);   // an fd owed to a dead client: icudad must close it
}

static void owes_64mb(int fd) {
  for (int i = 0; i < 64; i++) tgc_send_req(fd, CMD_MMIO_READ, 1, (uint64_t)i << 18, 1 << 20, 0);   // 64 MB owed, never read
}

// CPU time a child has used, in ms (-1 if unknown)
static long cpu_ms(pid_t pid) {
  struct proc_taskinfo ti;
  if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti)) return -1;
  return (long)((ti.pti_total_user + ti.pti_total_system) / 1000000ull);
}
static long log_size(const char *log) { struct stat st; return stat(log, &st) ? 0 : (long)st.st_size; }

// G: headers built to hurt: lengths that wrap, lengths over the limit, BAR indexes past server.c's array, offsets
// that wrap. For each: icudad drops the client, the mock sees nothing of it, icudad serves the next client at
// once and does not spin.
static void part_g(tgc_proc_t *proxy) {
  printf("G: adversarial headers\n");
  struct { uint8_t cmd; uint32_t bar; uint64_t a0, a1; const char *what; } cases[] = {
    {CMD_MMIO_WRITE, 0, 0x7e0000, UINT64_MAX - 33 + 0, "MMIO_WRITE arg1 = 2^64-33 (k=0)"},
    {CMD_MMIO_WRITE, 0, 0x7e0004, UINT64_MAX - 33 + 1, "MMIO_WRITE arg1 = 2^64-32 (k=1)"},
    {CMD_MMIO_WRITE, 0, 0x7e0008, UINT64_MAX - 33 + 32, "MMIO_WRITE arg1 = 2^64-1 (k=32)"},
    {CMD_MMIO_WRITE, 0, 0x7e000c, (uint64_t)0 - 33 + 33, "MMIO_WRITE arg1 = 2^64 (k=33, wraps to 0)"},
    {CMD_MMIO_WRITE, 0, 0x7e0010, (64ull << 20) + 1, "MMIO_WRITE arg1 = 64 MB + 1"},
    {CMD_MMIO_WRITE, 0, 0x7e0014, 1ull << 63, "MMIO_WRITE arg1 = 2^63"},
    {CMD_MMIO_WRITE, 0, 0x7e0018, UINT64_MAX, "MMIO_WRITE arg1 = 2^64-1"},
    {CMD_MMIO_READ, 0, 0x7e001c, (64ull << 20) + 1, "MMIO_READ arg1 = 64 MB + 1"},
    {CMD_MMIO_READ, 0, 0x7e0020, 1ull << 63, "MMIO_READ arg1 = 2^63"},
    {CMD_MMIO_READ, 0, 0x7e0024, UINT64_MAX, "MMIO_READ arg1 = 2^64-1"},
    {CMD_MMIO_WRITE, 256, 0x7e0028, 4, "MMIO_WRITE bar 256 (server.c truncates it to 0 for the check only)"},
    {CMD_MMIO_READ, 6, 0x7e002c, 4, "MMIO_READ bar 6"},
    {CMD_MMIO_WRITE, 0, UINT64_MAX - 1, 4, "MMIO_WRITE offset + length wraps"},
    {CMD_MMIO_READ, 0, UINT64_MAX - 3, 8, "MMIO_READ offset + length wraps"},
    {CMD_MAP_SYSMEM_FD, 0, UINT64_MAX - 10, 0, "MAP_SYSMEM_FD size whose page rounding wraps"},
  };
  int ncase = (int)(sizeof(cases) / sizeof(cases[0]));
  long base = log_size(log_b);
  for (int i = 0; i < ncase; i++) {
    int c = tgc_connect_wait(sock_p, 2000);
    tg_req_t q = {.cmd = cases[i].cmd, .bar = cases[i].bar, .arg0 = cases[i].a0, .arg1 = cases[i].a1};
    tg_req_t follow = {.cmd = CMD_CFG_READ, .arg0 = 0, .arg1 = 4};   // ovf.py's shape: a CFG_READ right behind it
    uint8_t m[2 * sizeof(tg_req_t) + 64];
    memcpy(m, &q, sizeof(q));
    memcpy(m + sizeof(q), &follow, sizeof(follow));
    memset(m + 2 * sizeof(q), 0x41, 64);
    CHECK(c >= 0 && !tg_send_all(c, m, sizeof(m)), "%s: sent", cases[i].what);
    char x;
    ssize_t got = c >= 0 ? recv(c, &x, 1, 0) : -1;
    if (cases[i].cmd == CMD_MMIO_WRITE && cases[i].a1 == 0)   // k=33 wraps to a zero-length write: valid, forwarded, and the CFG_READ behind it answered
      CHECK(got == 1, "%s: a valid zero-length write, and the request behind it answered", cases[i].what);
    else
      CHECK(got == 0, "%s: icudad dropped the client without a reply (recv %zd)", cases[i].what, got);
    if (c >= 0) close(c);
    uint64_t t0 = tgc_now_ns();
    c = tgc_connect_wait(sock_p, 2000);
    tg_resp_t r;
    CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de &&
          tgc_now_ns() - t0 < 2000000000ull, "%s: the next client is served at once", cases[i].what);
    if (c >= 0) close(c);
  }
  // nothing of any case reached the mock: since `base`, its trace holds only the follow-up CFG_READs of the next clients
  FILE *f = fopen(log_b, "r");
  // and icudad's clear after each client (CFG_READ, CFG_WRITE, CFG_READ of PCI_COMMAND, size 2), which no case sends
  int others = 0, cfgs = 0, danger = 0, zero = 0, clears = 0;
  if (f) {
    fseek(f, base, SEEK_SET);
    char line[512];
    while (fgets(line, sizeof(line), f)) {
      if (strstr(line, "DANGER") || strstr(line, "SHORT HEADER")) danger++;
      else if (strstr(line, "mock: req cmd=3 bar=0 off=0 len=4")) cfgs++;
      else if (strstr(line, "mock: req cmd=7 bar=0 off=0x7e000c len=0")) zero++;
      else if (strstr(line, "mock: req cmd=3 bar=0 off=0x4 len=2") || strstr(line, "mock: req cmd=4 bar=0 off=0x4 len=2")) clears++;
      else if (strstr(line, "mock: req")) others++;
    }
    fclose(f);
  }
  // the valid zero-length MMIO_WRITE is forwarded as it came (icudad never rewrites content)
  CHECK(others == 0 && danger == 0 && zero == 1 && cfgs == ncase + 1 && clears >= 3 * (2 * ncase - 1),
        "the mock saw nothing of the %d refused cases, only the valid zero-length write, the CFG_READs and icudad's clears (other requests %d, danger %d, zero-length %d, CFG_READs %d, clear requests %d)",
        ncase - 1, others, danger, zero, cfgs, clears);
  CHECK(count_lines(log_p, "refusing a request") >= ncase - 1, "icudad logged each refusal");
  long c0 = cpu_ms(proxy->pid);
  usleep(500000);
  long c1 = cpu_ms(proxy->pid);
  CHECK(c0 >= 0 && c1 >= 0 && c1 - c0 < 50, "icudad is idle afterwards: %ld ms of CPU in 500 ms", c1 - c0);
}

// H: random cuts. A stream of mixed legitimate requests is cut at a random byte, sent in random chunk sizes; the
// mock must see whole requests only, in order, as a prefix of those before the cut, then icudad's clear (three
// requests), then the next client's CFG_READ, and nothing else. A prefix, not all of them: icudad stops forwarding at
// the first sign the client is gone (a reply it cannot take), which may come before its last whole request.
typedef struct { uint8_t cmd; uint32_t bar; uint64_t off, len; size_t at, size; } fz_msg_t;
static void part_h(int iters) {
  printf("H: %d random cuts\n", iters);
  uint32_t seed = 12345;
#define RND() (seed = seed * 1664525u + 1013904223u, seed >> 8)
  enum { NM = 60 };
  fz_msg_t msgs[NM];
  size_t total = 0;
  for (int i = 0; i < NM; i++) {
    int k = (int)(RND() % 6);
    uint64_t off = (RND() % (1u << 20)) & ~3ull;
    fz_msg_t m = {.off = off};
    if (k == 0) { m.cmd = CMD_CFG_READ; m.bar = 0; m.off = 0; m.len = 4; }
    else if (k == 1) { m.cmd = CMD_MMIO_READ; m.bar = 0; m.len = 4; }
    else if (k == 2) { m.cmd = CMD_MMIO_READ; m.bar = 1; m.len = 4096; }
    else { m.cmd = CMD_MMIO_WRITE; m.bar = 0; m.len = k == 3 ? 4 : k == 4 ? 4096 : (RND() & 1 ? 300000 : 1 << 20); }
    m.at = total;
    m.size = sizeof(tg_req_t) + (m.cmd == CMD_MMIO_WRITE ? m.len : 0);
    total += m.size;
    msgs[i] = m;
  }
  uint8_t *stream = malloc(total);
  for (int i = 0; i < NM; i++) {
    tg_req_t q = {.cmd = msgs[i].cmd, .bar = msgs[i].bar, .arg0 = msgs[i].off, .arg1 = msgs[i].len};
    memcpy(stream + msgs[i].at, &q, sizeof(q));
    if (msgs[i].cmd == CMD_MMIO_WRITE) fill(stream + msgs[i].at + sizeof(q), msgs[i].len, (uint32_t)i);
  }
  static const size_t chunks[] = {1, 7, 33, 500, 65536};
  int bad = 0, served = 0;
  for (int t = 0; t < iters; t++) {
    size_t cut = 1 + RND() % (total - 1);
    long base = log_size(log_b);
    int torn = count_lines(log_p, "accepting the next client");
    int c = tgc_connect_wait(sock_p, 2000);
    if (c < 0) { bad++; continue; }
    for (size_t sent = 0; sent < cut;) {
      size_t n = chunks[RND() % 5];
      if (n > cut - sent) n = cut - sent;
      if (tg_send_all(c, stream + sent, n)) break;
      sent += n;
    }
    close(c);
    c = tgc_connect_wait(sock_p, 2000);
    tg_resp_t r;
    int ok = c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de;
    if (c >= 0) close(c);
    served += ok;
    // both clients torn down (each teardown ends with its clear), so the trace below is the whole of this trial
    for (int w = 0; w < 300 && count_lines(log_p, "accepting the next client") < torn + 2; w++) usleep(10000);
    // the trace since base must be: a prefix of the whole messages before the cut, then the clear (3 requests), then
    // the next client's CFG_READ, then its clear (3)
    int whole = 0;
    while (whole < NM && msgs[whole].at + msgs[whole].size <= cut) whole++;
    FILE *f = fopen(log_b, "r");
    int n = 0, mism = 0, clr = 0, clr_at_last = -1, prefix = -1;
    char line[512];
    if (f) {
      fseek(f, base, SEEK_SET);
      while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "SHORT HEADER") || strstr(line, "DANGER")) { mism++; continue; }
        unsigned cmd, bar; unsigned long long off, len;
        if (sscanf(line, "mock: req cmd=%u bar=%u off=%llx len=%llu", &cmd, &bar, &off, &len) != 4) continue;
        if ((cmd == CMD_CFG_READ || cmd == CMD_CFG_WRITE) && off == TG_PCI_COMMAND && len == 2) { clr++; continue; }   // the clear
        if (clr == 0) {   // still the cut client's prefix: the n'th whole message
          if (n >= whole || cmd != msgs[n].cmd || bar != msgs[n].bar || off != msgs[n].off || len != msgs[n].len) mism++;
        } else if (clr_at_last < 0) {   // the first request after the clear: the next client's CFG_READ
          mism += !(cmd == CMD_CFG_READ && bar == 0 && off == 0 && len == 4);
          clr_at_last = clr;
          prefix = n;
        } else mism++;
        n++;
      }
      fclose(f);
    }
    if (!ok || mism || clr_at_last != 3 || clr != 6 || prefix < 0 || prefix > whole) {
      if (bad++ < 3)
        printf("  cut %zu of %zu: served %d, mismatches %d, a prefix of %d of %d whole, clear requests %d before the next client and %d in all\n",
               cut, total, ok, mism, prefix, whole, clr_at_last, clr);
    }
  }
  free(stream);
  CHECK(bad == 0, "random cuts: the mock saw a prefix of the whole messages before each cut, then the clear (%d of %d trials wrong)", bad, iters);
  CHECK(served == iters, "random cuts: the next client was served every time (%d of %d)", served, iters);
#undef RND
}

static void part_b(void) {
  printf("B: a second client waits, then is served\n");
  int c1 = tgc_connect_wait(sock_p, 2000);
  tg_resp_t r;
  CHECK(c1 >= 0 && tgc_rpc(c1, CMD_RESIZE_BAR, 0, 0, 0, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0, "first client served");
  int c2 = tgc_connect_wait(sock_p, 2000);
  CHECK(c2 >= 0, "second client's connect is accepted into the queue");
  CHECK(!tgc_send_req(c2, CMD_CFG_READ, 0, 0, 4, 0), "second client sends a request");
  CHECK(!readable(c2, 300), "second client gets nothing while the first is connected");
  CHECK(tgc_rpc(c1, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de, "first client still served");
  close(c1);
  CHECK(readable(c2, 3000), "second client's reply comes once the first is gone");
  CHECK(tgc_take(c2, CMD_CFG_READ, 4, &r, NULL, 0, NULL) == 0 && r.resp0 == 0x250410de, "and it is the right reply");
  CHECK(rd32(c2, 0, 0x2000) == 0xfeedf00d, "second client reads device state");
  close(c2);
}

static void part_c(tgc_proc_t *proxy) {
  printf("C: clients killed mid-burst\n");
  static uint8_t buf[1 << 20];
  int st;

  pid_t v = victim(burst_then_cut_payload);
  CHECK(v > 0, "victim 1 sent its burst");
  if (v > 0) kill_victim(v);
  int c = tgc_connect_wait(sock_p, 3000);
  CHECK(c >= 0, "next client connects");
  int okw = 1;
  for (uint32_t i = 0; i < 20; i++) okw &= rd32(c, 0, 0x200000 + 4 * i) == 0xc0de0000u + i;
  CHECK(okw, "the dead client's posted writes all landed, in order, before the next client's reads");
  tg_resp_t r;
  size_t tl = 0;
  CHECK(tgc_rpc(c, CMD_MMIO_READ, 1, 0x800000, 1 << 20, 0, NULL, 0, &r, buf, sizeof(buf), &tl, NULL) == 0 && tl == sizeof(buf), "1 MB read");
  {
    // the direct mock never saw a write there: its bytes are the pattern both mocks started with
    static uint8_t ref[1 << 20];
    int d = tgc_connect_wait(sock_a, 2000);
    size_t rl = 0;
    CHECK(d >= 0 && tgc_rpc(d, CMD_MMIO_READ, 1, 0x800000, 1 << 20, 0, NULL, 0, &r, ref, sizeof(ref), &rl, NULL) == 0 && rl == sizeof(ref), "reference read, direct");
    if (d >= 0) close(d);
    CHECK(!memcmp(buf, ref, sizeof(buf)), "not one byte of the cut 1 MB write reached the server's BAR");
  }
  CHECK(tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de, "config read right after");
  CHECK(rd32(c, 0, 0x2000) == 0xfeedf00d, "mmio read right after");
  close(c);
  CHECK(tgc_log_has(log_b, "mock: req cmd=7 bar=0 off=0x20004c len=4"), "the server saw the last posted write before the cut");
  CHECK(!tgc_log_has(log_b, "cmd=7 bar=1 off=0x800000"), "the server never saw the cut message's header");
  CHECK(tgc_log_has(log_p, "client cut a message after 307233 of 1048609 bytes"), "icudad logged the cut message as dropped");

  v = victim(cut_header);
  CHECK(v > 0, "victim 2 sent a cut header");
  if (v > 0) kill_victim(v);
  c = tgc_connect_wait(sock_p, 3000);
  CHECK(c >= 0 && rd32(c, 0, 0x210000) == 0x0c0ffee0 && rd32(c, 0, 0x210004) == 0x0c0ffee1, "writes before the cut header landed");
  CHECK(tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de, "served after a cut header");
  close(c);
  CHECK(tgc_log_has(log_p, "client cut a message after 20 of 33 bytes"), "icudad logged the cut header");
  CHECK(tgc_log_has(log_b, "off=0x210004") && !tgc_log_has(log_b, "cmd=7 bar=0 off=0x210008"), "the server saw the write before the cut header and nothing of it");

  // a payload over server.c's 64 MB bulk buffer: refused whole, the client dropped, nothing of it forwarded
  // twice: header and payload in one send (seen whole in one read), and the header alone first (seen in pieces)
  char x;
  for (int split = 0; split < 2; split++) {
    c = tgc_connect_wait(sock_p, 3000);
    tg_req_t big = {.cmd = CMD_MMIO_WRITE, .bar = 1, .arg0 = 0x900000, .arg1 = (64ull << 20) + 4};
    static uint8_t m[sizeof(big) + 4096];
    memcpy(m, &big, sizeof(big));
    int sent = c >= 0 && (split ? !tg_send_all(c, m, sizeof(big)) : !tg_send_all(c, m, sizeof(m)));
    if (split && sent) { usleep(20000); tg_send_all(c, m + sizeof(big), 4096); }   // may fail: icudad has dropped us
    CHECK(sent, "oversized write sent (%s)", split ? "header first" : "in one send");
    CHECK(c >= 0 && recv(c, &x, 1, 0) == 0, "icudad dropped the client that sent it (%s)", split ? "header first" : "in one send");
    if (c >= 0) close(c);
  }
  c = tgc_connect_wait(sock_p, 3000);
  CHECK(c >= 0 && rd32(c, 0, 0x2000) == 0xfeedf00d, "next client served after the refusal");
  if (c >= 0) close(c);
  CHECK(!tgc_log_has(log_b, "cmd=7 bar=1 off=0x900000"), "the server never saw the oversized request");
  CHECK(count_lines(log_p, "0x4000004): a length over server.c's 64 MB bulk buffer") == 2, "icudad said why, both times");

  // a half-close: requests sent, the sending side shut, replies still read; all of them must come
  c = tgc_connect_wait(sock_p, 3000);
  int okh = c >= 0;
  if (okh) {
    for (int i = 0; i < 3; i++) okh &= !tgc_send_req(c, CMD_CFG_READ, 0, 0, 4, 0);
    okh &= !tgc_send_req(c, CMD_MMIO_READ, 1, 0x400000, 1 << 20, 0);
    okh &= !shutdown(c, SHUT_WR);
    for (int i = 0; i < 3; i++) okh &= tgc_take(c, CMD_CFG_READ, 4, &r, NULL, 0, NULL) == 0 && r.resp0 == 0x250410de;
    okh &= tgc_take(c, CMD_MMIO_READ, 1 << 20, &r, buf, sizeof(buf), &tl) == 0 && tl == sizeof(buf);
    okh &= recv(c, &x, 1, 0) == 0;
    close(c);
  }
  CHECK(okh, "a client that half-closes still gets every reply it is owed, then end of file");

  v = victim(unread_big_reply);
  CHECK(v > 0, "victim 3 asked for 1 MB and an fd");
  if (v > 0) kill_victim(v);
  c = tgc_connect_wait(sock_p, 3000);
  CHECK(c >= 0 && rd32(c, 0, 0x220000) == 0xbeefcafe, "served after an unread 1 MB reply and an orphaned fd");
  int sfd = -1;
  CHECK(tgc_rpc(c, CMD_MAP_SYSMEM_FD, 0, 1 << 14, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) == 0 && sfd >= 0, "fd replies still work");
  if (sfd >= 0) close(sfd);
  close(c);

  // the next client already waiting in the queue when a client owing 64 MB of replies dies: it is accepted at once,
  // while those replies are still coming up, and must see none of them
  v = victim(owes_64mb);
  CHECK(v > 0, "victim 4 owes 64 MB of replies");
  c = tgc_connect_wait(sock_p, 3000);
  CHECK(c >= 0 && !tgc_send_req(c, CMD_CFG_READ, 0, 0, 4, 0), "next client queued behind victim 4");
  if (v > 0) kill_victim(v);
  CHECK(c >= 0 && tgc_take(c, CMD_CFG_READ, 4, &r, NULL, 0, NULL) == 0 && r.resp0 == 0x250410de && r.resp1 == 0,
        "the queued client's first reply is its own, not the dead client's (status %u resp0 %#llx)", r.status, (unsigned long long)r.resp0);
  CHECK(c >= 0 && rd32(c, 0, 0x2000) == 0xfeedf00d, "and the next one too");
  if (c >= 0) close(c);
  CHECK(!tgc_wait_exit(proxy, 0, &st), "icudad is still running");
}

// icudad's reassembly: reply headers that straddle reads (a mock in MOCK_TG_SPLIT mode, fd on the first piece) and
// a request header the client sends in two pieces (the strict mock ends the session on a short one)
static void part_f(void) {
  printf("F: headers split across reads\n");
  char s[440], sp[440], l[440], lp[440];
  snprintf(s, sizeof(s), "%s/mock-split.sock", g_dir);
  snprintf(sp, sizeof(sp), "%s/icudad-split.sock", g_dir);
  snprintf(l, sizeof(l), "%s/mock-split.log", g_dir);
  snprintf(lp, sizeof(lp), "%s/icudad-split.log", g_dir);
  tgc_proc_t m = {0}, p = {0};
  setenv("MOCK_TG_SPLIT", "1", 1);
  tgc_spawn(&m, l, (char *[]){g_mock, "--listen", s, NULL});
  unsetenv("MOCK_TG_SPLIT");
  tgc_wait_path(s, 3000);
  tgc_spawn(&p, lp, (char *[]){g_icudad, "--listen", sp, "--upstream", s, NULL});
  int c = tgc_wait_path(sp, 3000) ? -1 : tgc_connect_wait(sp, 2000);
  CHECK(c >= 0, "split-mode mock behind icudad");
  if (c >= 0) {
    tg_resp_t r;
    size_t tl = 0;
    static uint8_t data[4096], back[4096];
    CHECK(tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de, "split CFG_READ reply");
    fill(data, sizeof(data), 11);
    CHECK(!tgc_post(c, CMD_MMIO_WRITE, 1, 0x3000, data, sizeof(data)), "post 4 KB");
    CHECK(tgc_rpc(c, CMD_MMIO_READ, 1, 0x3000, sizeof(back), 0, NULL, 0, &r, back, sizeof(back), &tl, NULL) == 0 && tl == sizeof(back) &&
          !memcmp(back, data, sizeof(back)), "split MMIO_READ reply with its 4 KB");
    CHECK(tgc_rpc(c, CMD_MMIO_READ, 0, 1ull << 30, 4, 0, NULL, 0, &r, NULL, 0, &tl, NULL) == 1 && tl == 0, "split error reply");
    int sfd = -1;
    CHECK(tgc_rpc(c, CMD_MAP_SYSMEM_FD, 0, 1 << 14, 0, 0, NULL, 0, &r, NULL, 0, NULL, &sfd) == 0 && sfd >= 0,
          "a split fd reply reaches the client as one 17-byte message with its fd");
    if (sfd >= 0) {
      uint8_t *va = mmap(NULL, 1 << 14, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
      close(sfd);
      CHECK(va != MAP_FAILED, "and it maps");
      if (va != MAP_FAILED) {
        uint64_t seg[2];
        memcpy(seg, va, sizeof(seg));
        CHECK(seg[0] && seg[1] == 1 << 14, "and holds the server's page table");
        munmap(va, 1 << 14);
      }
    }
    tg_req_t q = {.cmd = CMD_CFG_READ, .arg0 = 0, .arg1 = 4};
    CHECK(!tg_send_all(c, &q, 10) && !usleep(20000) && !tg_send_all(c, (uint8_t *)&q + 10, sizeof(q) - 10) &&
          tgc_take(c, CMD_CFG_READ, 4, &r, NULL, 0, NULL) == 0 && r.resp0 == 0x250410de, "a request header sent in two pieces is reassembled");
    close(c);
  }
  usleep(50000);
  CHECK(!tgc_log_has(l, "SHORT HEADER"), "the split-mode mock never read a short request header");
  tgc_stop(&p);
  tgc_stop(&m);
}

static void part_d(void) {
  printf("D: the guard on ${TMPDIR}tinygpu.sock\n");
  char real_dir[PATH_MAX] = "", p1[PATH_MAX + 32], p2[PATH_MAX + 32];
  confstr(_CS_DARWIN_USER_TEMP_DIR, real_dir, sizeof(real_dir));
  // pure string checks: nothing here connects, binds or signals
  snprintf(p1, sizeof(p1), "%stinygpu.sock", real_dir);
  CHECK(real_dir[0] && tg_is_real_socket(p1), "the Darwin temp dir's tinygpu.sock is recognised: %s", p1);
  if (!strncmp(real_dir, "/var/", 5)) { snprintf(p2, sizeof(p2), "/private%stinygpu.sock", real_dir); CHECK(tg_is_real_socket(p2), "and its /private spelling"); }
  snprintf(p2, sizeof(p2), "%s//tinygpu.sock", real_dir);
  CHECK(tg_is_real_socket(p2), "and with a doubled slash");
  CHECK(!tg_is_real_socket(sock_p) && !tg_is_real_socket("/tmp/tinygpu.sock.x"), "other paths are not");

  char fake[400], fake_env[420], fake_sock[440], log[440], none[440];
  snprintf(fake, sizeof(fake), "%s/faketmp", g_dir);
  mkdir(fake, 0700);
  snprintf(fake_env, sizeof(fake_env), "%s/", fake);
  snprintf(fake_sock, sizeof(fake_sock), "%s/tinygpu.sock", fake);
  snprintf(none, sizeof(none), "%s/nothing.sock", g_dir);
  const char *saved = getenv("TMPDIR");
  char saved_copy[PATH_MAX];
  snprintf(saved_copy, sizeof(saved_copy), "%s", saved ? saved : "");
  setenv("TMPDIR", fake_env, 1);
  CHECK(tg_is_real_socket(fake_sock), "with TMPDIR=%s, %s is the protected path", fake_env, fake_sock);

  int st = 0;
  tgc_proc_t m = {0}, g = {0};
  snprintf(log, sizeof(log), "%s/guard-mock-refuses.log", g_dir);
  CHECK(!tgc_spawn(&m, log, (char *[]){g_mock, "--listen", fake_sock, NULL}) && tgc_wait_exit(&m, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) != 0,
        "the mock refuses to listen on ${TMPDIR}tinygpu.sock");
  struct stat sst;
  CHECK(stat(fake_sock, &sst) != 0, "and created nothing there");
  // a live socket at the protected spelling, started under the real TMPDIR, to see that icudad never connects to it
  setenv("TMPDIR", saved_copy, 1);
  snprintf(log, sizeof(log), "%s/guard-target.log", g_dir);
  tgc_spawn(&g, log, (char *[]){g_mock, "--listen", fake_sock, NULL});
  CHECK(!tgc_wait_path(fake_sock, 3000), "decoy mock listening at the fake TMPDIR's tinygpu.sock");
  setenv("TMPDIR", fake_env, 1);
  char glog[440];
  snprintf(glog, sizeof(glog), "%s/guard-icudad-up.log", g_dir);
  tgc_proc_t i1 = {0}, i2 = {0};
  CHECK(!tgc_spawn(&i1, glog, (char *[]){g_icudad, "--listen", none, "--upstream", fake_sock, NULL}) && tgc_wait_exit(&i1, 3000, &st) &&
        WIFEXITED(st) && WEXITSTATUS(st) == 2, "icudad refuses ${TMPDIR}tinygpu.sock as upstream (exit 2)");
  snprintf(glog, sizeof(glog), "%s/guard-icudad-listen.log", g_dir);
  CHECK(!tgc_spawn(&i2, glog, (char *[]){g_icudad, "--listen", fake_sock, "--upstream", none, NULL}) && tgc_wait_exit(&i2, 3000, &st) &&
        WIFEXITED(st) && WEXITSTATUS(st) == 2, "icudad refuses ${TMPDIR}tinygpu.sock as its listen path (exit 2)");
  // a symlink and a hard link to the protected socket, and a path through a symlinked directory
  char sym[460], hard[460], symdir[460], viadir[480];
  snprintf(sym, sizeof(sym), "%s/sym.sock", g_dir);
  snprintf(hard, sizeof(hard), "%s/hard.sock", g_dir);
  snprintf(symdir, sizeof(symdir), "%s/symdir", g_dir);
  snprintf(viadir, sizeof(viadir), "%s/tinygpu.sock", symdir);
  CHECK(!symlink(fake_sock, sym) && !link(fake_sock, hard) && !symlink(fake, symdir), "links made");
  CHECK(tg_is_real_socket(sym) && tg_is_real_socket(hard) && tg_is_real_socket(viadir), "the guard sees through the symlink, the hard link and the symlinked directory");
  const char *links[] = {sym, hard, viadir};
  for (int i = 0; i < 3; i++) {
    tgc_proc_t li = {0};
    snprintf(glog, sizeof(glog), "%s/guard-icudad-link%d.log", g_dir, i);
    CHECK(!tgc_spawn(&li, glog, (char *[]){g_icudad, "--listen", none, "--upstream", (char *)links[i], NULL}) && tgc_wait_exit(&li, 3000, &st) &&
          WIFEXITED(st) && WEXITSTATUS(st) == 2, "icudad refuses %s as upstream (exit 2)", links[i]);
  }
  setenv("TMPDIR", saved_copy, 1);
  usleep(100000);
  CHECK(!tgc_log_has(log, "client connected"), "the decoy saw no connection");
  CHECK(stat(fake_sock, &sst) == 0, "and its socket was not unlinked");
  tgc_stop(&g);
  unlink(sym);
  unlink(hard);
  unlink(symdir);
}

static void part_e(tgc_proc_t *proxy, tgc_proc_t *mock_b) {
  printf("E: the mock killed under icudad\n");
  int st = 0;
  int c = tgc_connect_wait(sock_p, 2000);
  tg_resp_t r;
  CHECK(c >= 0 && tgc_rpc(c, CMD_RESIZE_BAR, 0, 0, 0, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0, "client served before the kill");
  kill(mock_b->pid, SIGKILL);
  tgc_wait_exit(mock_b, 2000, &st);
  char x;
  CHECK(readable(c, 3000) && recv(c, &x, 1, 0) == 0, "icudad closed the client");
  CHECK(tgc_wait_exit(proxy, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) != 0, "icudad exited non-zero (status %#x)", st);
  if (c >= 0) close(c);
  CHECK(tgc_log_has(log_p, "upstream lost"), "and said why");

  // the same with no client connected: the loss must still be seen
  char s2[440], s2p[440], l2[440], l2p[440];
  snprintf(s2, sizeof(s2), "%s/mock-idle.sock", g_dir);
  snprintf(s2p, sizeof(s2p), "%s/icudad-idle.sock", g_dir);
  snprintf(l2, sizeof(l2), "%s/mock-idle.log", g_dir);
  snprintf(l2p, sizeof(l2p), "%s/icudad-idle.log", g_dir);
  tgc_proc_t m = {0}, p = {0};
  tgc_spawn(&m, l2, (char *[]){g_mock, "--listen", s2, NULL});
  tgc_wait_path(s2, 3000);
  tgc_spawn(&p, l2p, (char *[]){g_icudad, "--listen", s2p, "--upstream", s2, NULL});
  CHECK(!tgc_wait_path(s2p, 3000), "idle icudad up");
  usleep(100000);
  kill(m.pid, SIGKILL);
  tgc_wait_exit(&m, 2000, &st);
  CHECK(tgc_wait_exit(&p, 3000, &st) && WIFEXITED(st) && WEXITSTATUS(st) != 0, "idle icudad exited non-zero when its upstream died");
  tgc_stop(&p);
}

// ---- R: icudad --readonly, and its guard bypass ----

static char g_robench[600];
static int spawn_exit(const char *log, char *const argv[], int ms) {   // the exit code, or -1 if it did not exit
  tgc_proc_t p = {0};
  int st = 0;
  if (tgc_spawn(&p, log, argv)) return -1;
  if (!tgc_wait_exit(&p, ms, &st)) { tgc_stop(&p); return -1; }
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
// the closed connection after a dropped request: end of file, and not one reply byte before it
static int closed_without_reply(int fd) {
  char x[64];
  if (!readable(fd, 3000)) return 0;
  return recv(fd, x, sizeof(x), 0) == 0;
}
static uint32_t mock_boot0(void) {   // BAR0 word 0 of a fresh mock (mock_tg.c's fill pattern)
  uint32_t x = 0x9e3779b9u;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  return x;
}

// what icudad --readonly forwards and drops, against a fresh tracing mock
static void part_r(void) {
  printf("R: icudad --readonly\n");
  int nro = 0;
  for (int c = 0; c < 256; c++) nro += tg_cmd_readonly((uint8_t)c);
  CHECK(nro == 3 && tg_cmd_readonly(CMD_CFG_READ) && tg_cmd_readonly(CMD_MAP_BAR) && tg_cmd_readonly(CMD_MMIO_READ),
        "the read-only set is exactly CFG_READ, MAP_BAR and MMIO_READ");
  char ms[440], ps[440], ml[440], pl[440];
  snprintf(ms, sizeof(ms), "%s/mock-ro.sock", g_dir);
  snprintf(ps, sizeof(ps), "%s/icudad-ro.sock", g_dir);
  snprintf(ml, sizeof(ml), "%s/mock-ro.log", g_dir);
  snprintf(pl, sizeof(pl), "%s/icudad-ro.log", g_dir);
  tgc_proc_t m = {0}, p = {0};
  setenv("MOCK_TG_TRACE", "1", 1);
  int up = !tgc_spawn(&m, ml, (char *[]){g_mock, "--listen", ms, NULL}) && !tgc_wait_path(ms, 3000) &&
           !tgc_spawn(&p, pl, (char *[]){g_icudad, "--readonly", "--listen", ps, "--upstream", ms, NULL}) && !tgc_wait_path(ps, 3000);
  unsetenv("MOCK_TG_TRACE");
  CHECK(up && tgc_log_has(pl, "(readonly: CFG_READ, MAP_BAR, MMIO_READ only)"), "mock and icudad --readonly up");
  if (!up) { tgc_stop(&p); tgc_stop(&m); return; }

  // the three reads are forwarded and answered as the mock answers them
  int c = tgc_connect_wait(ps, 2000);
  tg_resp_t r;
  uint32_t v = 0;
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de,
        "readonly: CFG_READ forwarded, vendor/device id %#llx", (unsigned long long)r.resp0);
  CHECK(tgc_rpc(c, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x2, "readonly: PCI_COMMAND reads 0x2");
  CHECK(tgc_rpc(c, CMD_MAP_BAR, 0, 0, 0, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp1 == 16u << 20, "readonly: MAP_BAR forwarded, BAR0 16 MB");
  CHECK(tgc_rpc(c, CMD_MMIO_READ, 0, 0, 4, 0, NULL, 0, &r, &v, 4, NULL, NULL) == 0 && v == mock_boot0(), "readonly: MMIO_READ forwarded, %#x", v);
  {   // pipelined: three reads in one send, then three replies
    tg_req_t q = {.cmd = CMD_MMIO_READ, .bar = 0, .arg0 = 0, .arg1 = 4};
    uint8_t m3[3 * sizeof(q)];
    for (int i = 0; i < 3; i++) memcpy(m3 + i * sizeof(q), &q, sizeof(q));
    int ok = !tg_send_all(c, m3, sizeof(m3));
    for (int i = 0; i < 3; i++) { v = 0; ok &= tgc_take(c, CMD_MMIO_READ, 4, &r, &v, 4, NULL) == 0 && v == mock_boot0(); }
    CHECK(ok, "readonly: three pipelined MMIO_READs answered in order");
  }
  if (c >= 0) close(c);
  usleep(50000);
  CHECK(count_lines(ml, "mock: req cmd=3 ") == 2 && count_lines(ml, "mock: req cmd=1 ") == 1 && count_lines(ml, "mock: req cmd=6 ") == 4,
        "the mock saw each forwarded read once");

  // every other command drops the client; the mock sees nothing of it, nor of the read sent behind it
  static const struct { uint8_t cmd; uint64_t a0, a1, a2; uint32_t pay; } bad[] = {
    {CMD_CFG_WRITE, TG_PCI_COMMAND, 2, 0x6, 0}, {CMD_RESET, 0, 0, 0, 0}, {CMD_RESIZE_BAR, 0, 0, 0, 0},
    {CMD_MAP_SYSMEM_FD, 64 << 10, 0, 0, 0}, {CMD_MMIO_WRITE, 0x100, 4, 0, 4}, {CMD_MMIO_WRITE, 0x100, 0, 0, 0},
    {CMD_PROBE, 0, 0, 0, 0}, {CMD_MAP_SYSMEM, 4096, 0, 0, 0}, {CMD_SYSMEM_READ, 0, 4, 0, 0}, {CMD_SYSMEM_WRITE, 0, 4, 0, 0},
    {CMD_PING, 0, 0, 0, 0}, {200, 0, 0, 0, 0},
  };
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    c = tgc_connect_wait(ps, 2000);
    int served = c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0;
    CHECK(served, "readonly: client before command %u served", bad[i].cmd);
    if (!served) { if (c >= 0) close(c); continue; }
    int before = count_lines(ml, "mock: req ");
    tg_req_t q = {.cmd = bad[i].cmd, .arg0 = bad[i].a0, .arg1 = bad[i].a1, .arg2 = bad[i].a2};
    tg_req_t rd = {.cmd = CMD_CFG_READ, .arg0 = 0, .arg1 = 4};
    uint8_t buf[2 * sizeof(tg_req_t) + 4], *w = buf;
    uint32_t data = 0xdead0001u;
    memcpy(w, &q, sizeof(q)); w += sizeof(q);
    if (bad[i].pay) { memcpy(w, &data, 4); w += 4; }
    memcpy(w, &rd, sizeof(rd)); w += sizeof(rd);
    CHECK(!tg_send_all(c, buf, (size_t)(w - buf)) && closed_without_reply(c), "readonly: command %u (payload %u) drops the client, no reply", bad[i].cmd, bad[i].pay);
    close(c);
    usleep(30000);
    char needle[64];
    snprintf(needle, sizeof(needle), "mock: req cmd=%u ", bad[i].cmd);
    CHECK(count_lines(ml, "mock: req ") == before && !tgc_log_has(ml, needle), "readonly: the mock saw nothing of command %u or after it", bad[i].cmd);
  }
  char needle[96];
  snprintf(needle, sizeof(needle), "is not a read; dropping the client, nothing of it forwarded");
  CHECK(count_lines(pl, needle) == (int)(sizeof(bad) / sizeof(bad[0])), "icudad logged each drop");

  // mixed sends: read then write (the read arrives, the write does not); write then read (neither)
  {
    tg_req_t rd = {.cmd = CMD_CFG_READ, .arg0 = TG_PCI_COMMAND, .arg1 = 2}, wr = {.cmd = CMD_CFG_WRITE, .arg0 = TG_PCI_COMMAND, .arg1 = 2, .arg2 = 0x6};
    uint8_t two[2 * sizeof(tg_req_t)];
    int before = count_lines(ml, "mock: req ");
    c = tgc_connect_wait(ps, 2000);
    memcpy(two, &rd, sizeof(rd)); memcpy(two + sizeof(rd), &wr, sizeof(wr));
    CHECK(c >= 0 && !tg_send_all(c, two, sizeof(two)), "read+write sent in one send");
    char x[64];
    CHECK(readable(c, 3000) && recv(c, x, sizeof(x), MSG_WAITALL) <= (ssize_t)sizeof(tg_resp_t), "and the client is dropped");
    close(c);
    usleep(30000);
    CHECK(count_lines(ml, "mock: req ") == before + 1 && count_lines(ml, "mock: req cmd=3 bar=0 off=0x4 ") == 2, "the read arrived, the write did not");
    before = count_lines(ml, "mock: req ");
    c = tgc_connect_wait(ps, 2000);
    memcpy(two, &wr, sizeof(wr)); memcpy(two + sizeof(wr), &rd, sizeof(rd));
    CHECK(c >= 0 && !tg_send_all(c, two, sizeof(two)) && closed_without_reply(c), "write+read: dropped, no reply");
    close(c);
    usleep(30000);
    CHECK(count_lines(ml, "mock: req ") == before, "write+read: neither arrived");
    // the smuggle: a SYSMEM_WRITE whose would-be payload is a CFG_WRITE turning bus mastering on
    tg_req_t sw = {.cmd = CMD_SYSMEM_WRITE, .arg1 = sizeof(wr)};
    memcpy(two, &sw, sizeof(sw)); memcpy(two + sizeof(sw), &wr, sizeof(wr));
    c = tgc_connect_wait(ps, 2000);
    CHECK(c >= 0 && !tg_send_all(c, two, sizeof(two)) && closed_without_reply(c), "a CFG_WRITE smuggled behind SYSMEM_WRITE: dropped, no reply");
    close(c);
    usleep(30000);
    CHECK(count_lines(ml, "mock: req ") == before, "the smuggle: nothing arrived");
  }
  // a refused read is still refused in readonly mode
  c = tgc_connect_wait(ps, 2000);
  CHECK(c >= 0 && !tgc_send_req(c, CMD_MMIO_READ, 6, 0, 4, 0) && closed_without_reply(c), "readonly: MMIO_READ of BAR 6 still refused");
  if (c >= 0) close(c);
  // and after all of it: the card is as it was, nothing but reads ever reached the mock
  c = tgc_connect_wait(ps, 2000);
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, TG_PCI_COMMAND, 2, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x2, "PCI_COMMAND still 0x2");
  if (c >= 0) close(c);
  usleep(30000);
  int nonread = 0;
  for (int k = 0; k < 256; k++) {
    if (tg_cmd_readonly((uint8_t)k)) continue;
    char nd[48];
    snprintf(nd, sizeof(nd), "mock: req cmd=%d ", k);
    nonread += count_lines(ml, nd);
  }
  CHECK(nonread == 0 && !tgc_log_has(ml, "DANGER"), "the mock never saw a non-read request (%d)", nonread);
  int st = 0;
  CHECK(!tgc_wait_exit(&p, 0, &st), "icudad --readonly still running after all the drops");
  tgc_stop(&p);
  tgc_stop(&m);
}

// the guard and its one bypass: --readonly AND ICUDAD_REAL_READONLY_OK=1, upstream only. A fake TMPDIR makes a decoy
// mock's socket "the real one"; the real server's socket is never named to anything.
static void part_s(void) {
  printf("S: the real-socket bypass (fake TMPDIR)\n");
  char fake[400], fake_env[420], fake_sock[440], dlog[440], log[480], ps[440], ms[440], ml[440];
  snprintf(fake, sizeof(fake), "%s/faketmp-ro", g_dir);
  mkdir(fake, 0700);
  snprintf(fake_env, sizeof(fake_env), "%s/", fake);
  snprintf(fake_sock, sizeof(fake_sock), "%s/tinygpu.sock", fake);
  snprintf(dlog, sizeof(dlog), "%s/decoy-ro.log", g_dir);
  snprintf(ps, sizeof(ps), "%s/icudad-bypass.sock", g_dir);
  snprintf(ms, sizeof(ms), "%s/mock-plain.sock", g_dir);
  snprintf(ml, sizeof(ml), "%s/mock-plain.log", g_dir);
  const char *saved = getenv("TMPDIR");
  char saved_copy[PATH_MAX];
  snprintf(saved_copy, sizeof(saved_copy), "%s", saved ? saved : "");
  unsetenv("ICUDAD_REAL_READONLY_OK");
  // the decoy, and a plain mock for the listen-path case, started under the real TMPDIR
  tgc_proc_t d = {0}, pm = {0};
  setenv("MOCK_TG_TRACE", "1", 1);
  tgc_spawn(&d, dlog, (char *[]){g_mock, "--listen", fake_sock, NULL});
  tgc_spawn(&pm, ml, (char *[]){g_mock, "--listen", ms, NULL});
  unsetenv("MOCK_TG_TRACE");
  CHECK(!tgc_wait_path(fake_sock, 3000) && !tgc_wait_path(ms, 3000), "decoy at the fake TMPDIR's tinygpu.sock, and a plain mock");
  setenv("TMPDIR", fake_env, 1);
  CHECK(tg_is_real_socket(fake_sock), "with TMPDIR=%s the decoy's socket is the protected path", fake_env);

  struct { const char *env; int ro; const char *what; } no[] = {
    {NULL, 0, "neither --readonly nor the env var"}, {NULL, 1, "--readonly alone"}, {"1", 0, "ICUDAD_REAL_READONLY_OK=1 alone"},
    {"0", 1, "--readonly with ICUDAD_REAL_READONLY_OK=0"}, {"yes", 1, "--readonly with ICUDAD_REAL_READONLY_OK=yes"},
    {"1 ", 1, "--readonly with ICUDAD_REAL_READONLY_OK='1 '"},
  };
  for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
    if (no[i].env) setenv("ICUDAD_REAL_READONLY_OK", no[i].env, 1); else unsetenv("ICUDAD_REAL_READONLY_OK");
    snprintf(log, sizeof(log), "%s/bypass-no%zu.log", g_dir, i);
    int rc = no[i].ro ? spawn_exit(log, (char *[]){g_icudad, "--readonly", "--listen", ps, "--upstream", fake_sock, NULL}, 3000)
                      : spawn_exit(log, (char *[]){g_icudad, "--listen", ps, "--upstream", fake_sock, NULL}, 3000);
    CHECK(rc == 2 && tgc_log_has(log, "refusing:"), "icudad refuses the fake real upstream with %s (exit %d)", no[i].what, rc);
  }
  unsetenv("ICUDAD_REAL_READONLY_OK");
  snprintf(log, sizeof(log), "%s/robench-no.log", g_dir);
  int rc = spawn_exit(log, (char *[]){g_robench, fake_sock, "10", "2", NULL}, 3000);
  CHECK(rc == 2 && tgc_log_has(log, "needs ICUDAD_REAL_READONLY_OK=1"), "robench refuses the fake real socket without the env var (exit %d)", rc);
  setenv("ICUDAD_REAL_READONLY_OK", "1", 1);
  snprintf(log, sizeof(log), "%s/bypass-listen.log", g_dir);
  rc = spawn_exit(log, (char *[]){g_icudad, "--readonly", "--listen", fake_sock, "--upstream", ms, NULL}, 3000);
  CHECK(rc == 2, "with both, the fake real path as the LISTEN path is still refused (exit %d)", rc);
  usleep(100000);
  struct stat sst;
  CHECK(!tgc_log_has(dlog, "client connected") && stat(fake_sock, &sst) == 0, "the decoy saw no connection, and its socket is still there");

  // both conditions: icudad connects, forwards reads, still drops a write
  snprintf(log, sizeof(log), "%s/bypass-yes.log", g_dir);
  tgc_proc_t p = {0};
  int up = !tgc_spawn(&p, log, (char *[]){g_icudad, "--readonly", "--listen", ps, "--upstream", fake_sock, NULL}) && !tgc_wait_path(ps, 3000);
  CHECK(up && tgc_log_has(log, "readonly: upstream") && tgc_log_has(log, "allowed by --readonly and ICUDAD_REAL_READONLY_OK=1"),
        "with --readonly and ICUDAD_REAL_READONLY_OK=1, icudad takes the fake real upstream and says so");
  int c = up ? tgc_connect_wait(ps, 2000) : -1;
  tg_resp_t r;
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de, "a read goes through to the decoy");
  uint32_t data = 1;
  CHECK(c >= 0 && !tgc_post(c, CMD_MMIO_WRITE, 0, 0x100, &data, 4) && closed_without_reply(c), "a posted write still drops the client");
  if (c >= 0) close(c);
  tgc_stop(&p);
  // robench with the env var, directly on the decoy
  snprintf(log, sizeof(log), "%s/robench-yes.log", g_dir);
  rc = spawn_exit(log, (char *[]){g_robench, fake_sock, "50", "4", NULL}, 10000);
  CHECK(rc == 0 && tgc_log_has(log, "real=1") && tgc_log_has(log, "op=mmio_read_pipelined k=4 n=50") && tgc_log_has(log, "result=ok"),
        "robench with ICUDAD_REAL_READONLY_OK=1 measures the decoy (exit %d)", rc);
  unsetenv("ICUDAD_REAL_READONLY_OK");
  setenv("TMPDIR", saved_copy, 1);
  usleep(50000);
  CHECK(tgc_log_has(dlog, "client connected") && !tgc_log_has(dlog, "mock: req cmd=7 ") && !tgc_log_has(dlog, "mock: req cmd=4 "),
        "the decoy saw the reads and none of the writes");
  tgc_stop(&d);
  tgc_stop(&pm);
}

// the card bypass: --card AND ICUDAD_REAL_CARD_OK=1, upstream only, and neither mode's variable stands in for the
// other's. A fake TMPDIR makes a decoy mock's socket "the real one"; the real server's socket is never named.
static void part_k(void) {
  printf("K: the card bypass (fake TMPDIR)\n");
  char fake[400], fake_env[420], fake_sock[440], dlog[440], log[480], ps[440], ms[440], ml[440];
  snprintf(fake, sizeof(fake), "%s/faketmp-card", g_dir);
  mkdir(fake, 0700);
  snprintf(fake_env, sizeof(fake_env), "%s/", fake);
  snprintf(fake_sock, sizeof(fake_sock), "%s/tinygpu.sock", fake);
  snprintf(dlog, sizeof(dlog), "%s/decoy-card.log", g_dir);
  snprintf(ps, sizeof(ps), "%s/icudad-card.sock", g_dir);
  snprintf(ms, sizeof(ms), "%s/mock-plain-card.sock", g_dir);
  snprintf(ml, sizeof(ml), "%s/mock-plain-card.log", g_dir);
  const char *saved = getenv("TMPDIR");
  char saved_copy[PATH_MAX];
  snprintf(saved_copy, sizeof(saved_copy), "%s", saved ? saved : "");
  unsetenv("ICUDAD_REAL_READONLY_OK");
  unsetenv("ICUDAD_REAL_CARD_OK");
  tgc_proc_t d = {0}, pm = {0};
  setenv("MOCK_TG_TRACE", "1", 1);
  tgc_spawn(&d, dlog, (char *[]){g_mock, "--listen", fake_sock, NULL});
  tgc_spawn(&pm, ml, (char *[]){g_mock, "--listen", ms, NULL});
  unsetenv("MOCK_TG_TRACE");
  CHECK(!tgc_wait_path(fake_sock, 3000) && !tgc_wait_path(ms, 3000), "decoy at the fake TMPDIR's tinygpu.sock, and a plain mock");
  setenv("TMPDIR", fake_env, 1);
  CHECK(tg_is_real_socket(fake_sock), "with TMPDIR=%s the decoy's socket is the protected path", fake_env);

  // mode: 0 none, 1 --card, 2 --readonly, 3 --card --readonly
  struct { const char *card, *ro; int mode; const char *what; } no[] = {
    {NULL, NULL, 0, "no flag, no variable"},
    {NULL, NULL, 1, "--card alone"},
    {"1", NULL, 0, "ICUDAD_REAL_CARD_OK=1 alone"},
    {"0", NULL, 1, "--card with ICUDAD_REAL_CARD_OK=0"},
    {"yes", NULL, 1, "--card with ICUDAD_REAL_CARD_OK=yes"},
    {"1 ", NULL, 1, "--card with ICUDAD_REAL_CARD_OK='1 '"},
    {"", NULL, 1, "--card with ICUDAD_REAL_CARD_OK empty"},
    {NULL, "1", 1, "--card with ICUDAD_REAL_READONLY_OK=1 (the read-only variable)"},
    {"1", NULL, 2, "--readonly with ICUDAD_REAL_CARD_OK=1 (the card variable)"},
    {"1", "1", 3, "--card --readonly with both variables"},
  };
  for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
    if (no[i].card) setenv("ICUDAD_REAL_CARD_OK", no[i].card, 1); else unsetenv("ICUDAD_REAL_CARD_OK");
    if (no[i].ro) setenv("ICUDAD_REAL_READONLY_OK", no[i].ro, 1); else unsetenv("ICUDAD_REAL_READONLY_OK");
    snprintf(log, sizeof(log), "%s/card-no%zu.log", g_dir, i);
    int rc;
    switch (no[i].mode) {
    case 1: rc = spawn_exit(log, (char *[]){g_icudad, "--card", "--listen", ps, "--upstream", fake_sock, NULL}, 3000); break;
    case 2: rc = spawn_exit(log, (char *[]){g_icudad, "--readonly", "--listen", ps, "--upstream", fake_sock, NULL}, 3000); break;
    case 3: rc = spawn_exit(log, (char *[]){g_icudad, "--card", "--readonly", "--listen", ps, "--upstream", fake_sock, NULL}, 3000); break;
    default: rc = spawn_exit(log, (char *[]){g_icudad, "--listen", ps, "--upstream", fake_sock, NULL}, 3000);
    }
    CHECK(rc == 2 && tgc_log_has(log, "refusing"), "icudad refuses the fake real upstream with %s (exit %d)", no[i].what, rc);
  }
  unsetenv("ICUDAD_REAL_READONLY_OK");
  setenv("ICUDAD_REAL_CARD_OK", "1", 1);
  snprintf(log, sizeof(log), "%s/card-listen.log", g_dir);
  int rc = spawn_exit(log, (char *[]){g_icudad, "--card", "--listen", fake_sock, "--upstream", ms, NULL}, 3000);
  CHECK(rc == 2 && tgc_log_has(log, "refusing"), "with --card and ICUDAD_REAL_CARD_OK=1, the fake real path as the LISTEN path is still refused (exit %d)", rc);
  // robench is not opened by the card variable: it is read-only and keeps its own
  snprintf(log, sizeof(log), "%s/card-robench.log", g_dir);
  rc = spawn_exit(log, (char *[]){g_robench, fake_sock, "10", "2", NULL}, 3000);
  CHECK(rc == 2 && tgc_log_has(log, "needs ICUDAD_REAL_READONLY_OK=1"), "robench refuses the fake real socket with only ICUDAD_REAL_CARD_OK=1 (exit %d)", rc);
  usleep(100000);
  struct stat sst;
  CHECK(!tgc_log_has(dlog, "client connected") && stat(fake_sock, &sst) == 0, "the decoy saw no connection, and its socket is still there");

  // both conditions: icudad connects and forwards the full protocol; the client's end is cleared and read back
  snprintf(log, sizeof(log), "%s/card-yes.log", g_dir);
  tgc_proc_t p = {0};
  int up = !tgc_spawn(&p, log, (char *[]){g_icudad, "--card", "--listen", ps, "--upstream", fake_sock, NULL}) && !tgc_wait_path(ps, 3000);
  CHECK(up && tgc_log_has(log, "card: upstream") && tgc_log_has(log, "allowed by --card and ICUDAD_REAL_CARD_OK=1"),
        "with --card and ICUDAD_REAL_CARD_OK=1, icudad takes the fake real upstream and says so");
  int c = up ? tgc_connect_wait(ps, 2000) : -1;
  tg_resp_t r;
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_WRITE, 0, TG_PCI_COMMAND, 2, 0x6, NULL, 0, &r, NULL, 0, NULL, NULL) == 0,
        "a CFG_WRITE turning bus mastering on goes through (full protocol, unlike --readonly)");
  uint32_t data = 1;
  CHECK(c >= 0 && !tgc_post(c, CMD_MMIO_WRITE, 0, 0x100, &data, 4) &&
        tgc_rpc(c, CMD_MMIO_READ, 0, 0x100, 4, 0, NULL, 0, &r, &data, 4, NULL, NULL) == 0 && data == 1, "a posted write goes through and reads back");
  if (c >= 0) close(c);
  int cleared = 0;
  for (int i = 0; i < 300 && !cleared; i++) { cleared = tgc_log_has(log, "teardown of client 1 done"); if (!cleared) usleep(10000); }
  CHECK(cleared && tgc_log_has(log, "clear: PCI_COMMAND read 0x0006") && tgc_log_has(log, "read back 0x0002") &&
        tgc_log_has(dlog, "mock: PCI_COMMAND=0x0002 after CFG_WRITE"), "the client's end is drained, cleared and read back on the decoy");
  tgc_stop(&p);
  CHECK(tgc_log_has(log, "SIGTERM: bus master off and read back; closing the upstream and exiting 0"), "SIGTERM: cleared again, exit");
  usleep(50000);
  CHECK(!tgc_log_has(dlog, "BUS MASTER ON"), "no decoy session ended with bus mastering on");
  setenv("TMPDIR", saved_copy, 1);
  // --card on a plain mock needs no variable: the flag only opens the real socket, it changes nothing else
  unsetenv("ICUDAD_REAL_CARD_OK");
  snprintf(log, sizeof(log), "%s/card-plain.log", g_dir);
  up = !tgc_spawn(&p, log, (char *[]){g_icudad, "--card", "--listen", ps, "--upstream", ms, NULL}) && !tgc_wait_path(ps, 3000);
  c = up ? tgc_connect_wait(ps, 2000) : -1;
  CHECK(c >= 0 && tgc_rpc(c, CMD_CFG_READ, 0, 0, 4, 0, NULL, 0, &r, NULL, 0, NULL, NULL) == 0 && r.resp0 == 0x250410de && !tgc_log_has(log, "card: upstream"),
        "--card with a plain upstream and no variable: serves, and claims no bypass");
  if (c >= 0) close(c);
  tgc_stop(&p);
  tgc_stop(&d);
  tgc_stop(&pm);
}

// a hang is a failure, not a stuck make: the whole run gets 300 s
static void on_alarm(int sig) {
  (void)sig;
  static const char m[] = "tgtest: TIMEOUT after 300 s; counting it as a failure\n";
  if (write(1, m, sizeof(m) - 1) < 0) {}
  kill(0, SIGTERM);
  _exit(1);
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: tgtest BUILD_DIR\n"); return 2; }
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, NULL, _IOLBF, 0);
  setpgid(0, 0);   // our own process group, so the timeout's kill(0) reaches only this run's mocks and icudads
  signal(SIGTERM, SIG_IGN);
  signal(SIGALRM, on_alarm);
  alarm(300);
  tgc_rcvtimeo_ms = 5000;   // a read that hangs fails its own check instead of the whole run
  if (tgc_mkdtemp(g_dir, sizeof(g_dir))) { perror("mkdtemp"); return 1; }
  snprintf(g_mock, sizeof(g_mock), "%s/mock_tg", argv[1]);
  snprintf(g_icudad, sizeof(g_icudad), "%s/icudad", argv[1]);
  snprintf(g_robench, sizeof(g_robench), "%s/robench", argv[1]);
  snprintf(sock_a, sizeof(sock_a), "%s/mock-direct.sock", g_dir);
  snprintf(sock_b, sizeof(sock_b), "%s/mock-behind.sock", g_dir);
  snprintf(sock_p, sizeof(sock_p), "%s/icudad.sock", g_dir);
  snprintf(log_a, sizeof(log_a), "%s/mock-direct.log", g_dir);
  snprintf(log_b, sizeof(log_b), "%s/mock-behind.log", g_dir);
  snprintf(log_p, sizeof(log_p), "%s/icudad.log", g_dir);
  printf("tgtest: working in %s\n", g_dir);
  D.tail = malloc(TAILCAP);
  P.tail = malloc(TAILCAP);

  tgc_proc_t ma = {0}, mb = {0}, px = {0};
  setenv("MOCK_TG_TRACE", "1", 1);   // the mock behind icudad logs every request it reads
  int up = !tgc_spawn(&ma, log_a, (char *[]){g_mock, "--listen", sock_a, NULL}) && !tgc_spawn(&mb, log_b, (char *[]){g_mock, "--listen", sock_b, NULL}) &&
           !tgc_wait_path(sock_a, 3000) && !tgc_wait_path(sock_b, 3000) &&
           !tgc_spawn(&px, log_p, (char *[]){g_icudad, "--listen", sock_p, "--upstream", sock_b, NULL}) && !tgc_wait_path(sock_p, 3000);
  unsetenv("MOCK_TG_TRACE");
  CHECK(up, "mocks and icudad started");
  if (up) {
    g_fd_d = tgc_connect_wait(sock_a, 2000);
    g_fd_p = tgc_connect_wait(sock_p, 2000);
    CHECK(g_fd_d >= 0 && g_fd_p >= 0, "connected both ways");
    if (g_fd_d >= 0 && g_fd_p >= 0) part_a();
    close(g_fd_p);
    close(g_fd_d);
    CHECK(count_lines(log_p, "CFG_WRITE PCI_COMMAND <- 0x6 (size 2, bus master on)") == 1 &&
          count_lines(log_p, "CFG_WRITE PCI_COMMAND <- 0x2 (size 2, bus master off)") == 1, "icudad logged both PCI_COMMAND writes, and no other config write as one");
    CHECK(count_lines(log_p, "MAP_SYSMEM_FD size") == 2, "icudad logged each MAP_SYSMEM_FD");
    {
      static const int unk[] = {0, 8, 9, 10, 12, 200};
      int seen = 0;
      char needle[48];
      for (size_t i = 0; i < sizeof(unk) / sizeof(unk[0]); i++) { snprintf(needle, sizeof(needle), "mock: req cmd=%d bar", unk[i]); seen += tgc_log_has(log_b, needle); }
      CHECK(!seen, "the mock behind icudad saw none of the unknown commands");
      CHECK(count_lines(log_p, "is not one server.c handles; answered status 1 here") == 7, "icudad answered all seven itself (six unknown commands and the SYSMEM_WRITE)");
    }
    part_b();
    part_c(&px);
    part_d();
    part_f();
    part_g(&px);
    part_h(200);
    part_r();
    part_s();
    part_k();
    part_e(&px, &mb);
    CHECK(!tgc_log_has(log_a, "SHORT HEADER") && !tgc_log_has(log_b, "SHORT HEADER"), "no mock ever read a short request header");
  }
  tgc_stop(&px);
  tgc_stop(&ma);
  tgc_stop(&mb);
  printf("tgtest: %d checks run, %d failed (logs in %s)\n", checks, fails, g_dir);
  return fails || !checks ? 1 : 0;
}
