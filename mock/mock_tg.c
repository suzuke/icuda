// A stand-in for the TinyGPU server, for phase 0: no card, no IOKit. It speaks the protocol of server.c (macuda
// tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c) and answers every command at once from memory: a
// 4 KB config space, two BARs, and shared-memory DMA buffers handed over as real fds. It handles exactly the
// commands server.c handles and answers everything else as server.c's `default` does: status 1, nothing consumed.
//
// Kept from server.c on purpose: one client at a time with listen backlog 1; a request header read with ONE recv,
// and a short one ends the session (logged as SHORT HEADER, so a proxy that splits headers is caught); MMIO_WRITE
// posted, its payload consumed even when the range is bad; at most 128 DMA buffers per session; device state kept
// across sessions, DMA buffers freed at the end of each.
#include "../common/tg.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CFG_SIZE 4096
#define MAX_SYSMEM 128
#define BULK_MAX (64u << 20)
static const uint64_t BAR_SIZE[2] = {16u << 20, 32u << 20};

static uint8_t g_cfg[CFG_SIZE];
static uint8_t *g_bar[2];
static uint8_t *g_bulk;
static struct { uint8_t *va; size_t size; } g_sys[MAX_SYSMEM];
static int g_nsys;
static unsigned long g_short_headers;
static const char *g_path;
// MOCK_TG_SPLIT=1: every reply header goes in two sends 2 ms apart (5 bytes, with the fd if any, then 12), so a
// reader sees it straddle two reads. server.c never does this; it is here to exercise icudad's reassembly.
static int g_split;
// MOCK_TG_TRACE=1: one stderr line per request read, so a test can show what did and did not reach the server
static int g_trace;
// MOCK_TG_PCI_COMMAND=V: PCI_COMMAND starts as V instead of 0x0002 (a test sets bus master on this way, without a
// CFG_WRITE). MOCK_TG_FLIP_AFTER=N: once N requests have been read, PCI_COMMAND's bit 10 (interrupt disable)
// flips by itself, as if something else changed the card mid-run. Both are for robench's exit 3 and exit 4.
static unsigned long g_flip_after, g_nreq;

static void on_term(int sig) { (void)sig; if (g_path) unlink(g_path); _exit(0); }

static int send_resp(int fd, uint8_t status, uint64_t r0, uint64_t r1, int pass_fd) {
  tg_resp_t r = {.status = status, .resp0 = r0, .resp1 = r1};
  char cbuf[CMSG_SPACE(sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  struct iovec iov = {.iov_base = &r, .iov_len = sizeof(r)};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  if (pass_fd >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
  }
  if (!g_split) return sendmsg(fd, &msg, 0) == (ssize_t)sizeof(r) ? 0 : -1;
  iov.iov_len = 5;
  if (sendmsg(fd, &msg, 0) != 5) return -1;
  usleep(2000);
  return tg_send_all(fd, (uint8_t *)&r + 5, sizeof(r) - 5);
}

static int bar_ok(uint32_t bar, uint64_t off, uint64_t len) {
  return bar < 2 && len <= BULK_MAX && off <= BAR_SIZE[bar] && len <= BAR_SIZE[bar] - off;
}
static int map_sysmem_fd(int fd, uint64_t size) {
  if (g_nsys >= MAX_SYSMEM) return send_resp(fd, 1, 0, 0, -1);   // server.c: status 1, no message
  size_t sz = (size + 0xfff) & ~(size_t)0xfff;
  if (sz < 0x4000) sz = 0x4000;
  char name[64];
  snprintf(name, sizeof(name), "/icuda_mock_%d_%d", (int)getpid(), g_nsys);
  shm_unlink(name);
  int sfd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (sfd < 0) return send_resp(fd, 1, 0, 0, -1);
  shm_unlink(name);   // the fd keeps it; nothing is left behind by a killed mock
  uint8_t *va = MAP_FAILED;
  if (ftruncate(sfd, (off_t)sz) == 0) va = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
  if (va == MAP_FAILED) { close(sfd); return send_resp(fd, 1, 0, 0, -1); }
  // as the dext leaves it: (iova, length) pairs at the head of the buffer, ended by (0, 0); one fake segment
  uint64_t table[4] = {0x800000000ull + (uint64_t)g_nsys * 0x10000000ull, sz, 0, 0};
  memcpy(va, table, sizeof(table));
  g_sys[g_nsys].va = va;
  g_sys[g_nsys].size = sz;
  int idx = g_nsys++;
  int rc = send_resp(fd, 0, sz, (uint64_t)idx, sfd);
  close(sfd);
  return rc;
}

static uint64_t cfg_get(uint64_t off, uint64_t size) {
  uint64_t v = 0;
  if (off < CFG_SIZE && size <= 4 && off + size <= CFG_SIZE) memcpy(&v, g_cfg + off, size);
  return v;
}

// one session; returns when the client goes or breaks the protocol
static void serve(int fd) {
  tg_sockbuf(fd);
  tg_req_t q;
  for (;;) {
    ssize_t n = recv(fd, &q, sizeof(q), 0);   // ONE recv, as server.c does
    if (n == 0) break;
    if (n < 0) { if (errno == EINTR) continue; break; }
    if (n != (ssize_t)sizeof(q)) {
      g_short_headers++;
      fprintf(stderr, "mock: SHORT HEADER (%zd of %zu bytes); ending the session as server.c would\n", n, sizeof(q));
      break;
    }
    if (g_flip_after && ++g_nreq == g_flip_after) {
      g_cfg[TG_PCI_COMMAND + 1] ^= 0x04;
      fprintf(stderr, "mock: PCI_COMMAND bit 10 flipped after %lu requests\n", g_nreq);
    }
    if (g_trace)
      fprintf(stderr, "mock: req cmd=%u bar=%u off=%#llx len=%llu\n", q.cmd, q.bar, (unsigned long long)q.arg0, (unsigned long long)q.arg1);
    int rc = 0;
    // server.c:203-253, case for case; errors are status 1 with resp0 0 and no message, as server.c sends them
    switch (q.cmd) {
    case CMD_RESIZE_BAR: case CMD_RESET: rc = send_resp(fd, 0, 0, 0, -1); break;
    case CMD_MAP_BAR:
      rc = q.bar < 2 ? send_resp(fd, 0, 0x100000000ull * (q.bar + 1), BAR_SIZE[q.bar], -1) : send_resp(fd, 1, 0, 0, -1);
      break;
    case CMD_MAP_SYSMEM_FD: rc = map_sysmem_fd(fd, q.arg0); break;
    case CMD_CFG_READ:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4)) rc = send_resp(fd, 1, 0, 0, -1);
      else rc = send_resp(fd, 0, cfg_get(q.arg0, q.arg1), 0, -1);
      break;
    case CMD_CFG_WRITE:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4) || q.arg0 + q.arg1 > CFG_SIZE) { rc = send_resp(fd, 1, 0, 0, -1); break; }
      memcpy(g_cfg + q.arg0, &q.arg2, q.arg1);
      rc = send_resp(fd, 0, 0, 0, -1);
      break;
    case CMD_MMIO_READ: case CMD_MMIO_WRITE:
      // what would hurt the real server, logged loudly and the session ended; a test checks none of it ever arrives
      if (q.bar >= 6) { fprintf(stderr, "mock: DANGER bar %u: server.c would index past g_bars\n", q.bar); rc = -1; break; }
      if (q.arg1 > BULK_MAX) { fprintf(stderr, "mock: DANGER length %#llx: server.c would overflow g_bulk_buf\n", (unsigned long long)q.arg1); rc = -1; break; }
      if (q.arg0 > UINT64_MAX - q.arg1) { fprintf(stderr, "mock: DANGER offset+length wraps: server.c validate_bar would pass it\n"); rc = -1; break; }
      if (q.cmd == CMD_MMIO_READ) {
        if (!bar_ok(q.bar, q.arg0, q.arg1)) { rc = send_resp(fd, 1, 0, 0, -1); break; }
        rc = send_resp(fd, 0, q.arg1, 0, -1) || tg_send_all(fd, g_bar[q.bar] + q.arg0, q.arg1);
      } else {
        if (tg_recv_all(fd, g_bulk, q.arg1)) { rc = -1; break; }
        if (bar_ok(q.bar, q.arg0, q.arg1)) memcpy(g_bar[q.bar] + q.arg0, g_bulk, q.arg1);
      }
      break;
    default: rc = send_resp(fd, 1, 0, 0, -1);   // server.c:249-252: nothing consumed
    }
    if (rc) break;
  }
  for (int i = 0; i < g_nsys; i++) munmap(g_sys[i].va, g_sys[i].size);
  g_nsys = 0;
}

int main(int argc, char **argv) {
  const char *path = getenv("MOCK_TG_LISTEN");
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--listen") && i + 1 < argc) path = argv[++i];
    else { fprintf(stderr, "usage: mock_tg --listen PATH\n"); return 2; }
  }
  if (!path) { fprintf(stderr, "usage: mock_tg --listen PATH\n"); return 2; }
  signal(SIGPIPE, SIG_IGN);
  g_trace = getenv("MOCK_TG_TRACE") && !strcmp(getenv("MOCK_TG_TRACE"), "1");
  g_split = getenv("MOCK_TG_SPLIT") && !strcmp(getenv("MOCK_TG_SPLIT"), "1");
  // a fake card: the config space of a GA106 with memory decoding on and bus mastering off, BARs in a fixed pattern
  memset(g_cfg, 0, sizeof(g_cfg));
  uint32_t id = 0x250410de, cmd = getenv("MOCK_TG_PCI_COMMAND") ? (uint32_t)strtoul(getenv("MOCK_TG_PCI_COMMAND"), NULL, 0) : 0x0002;
  g_flip_after = getenv("MOCK_TG_FLIP_AFTER") ? strtoul(getenv("MOCK_TG_FLIP_AFTER"), NULL, 0) : 0;
  memcpy(g_cfg, &id, 4);
  memcpy(g_cfg + TG_PCI_COMMAND, &cmd, 2);
  g_bulk = malloc(BULK_MAX);
  for (int b = 0; b < 2; b++) {
    g_bar[b] = malloc(BAR_SIZE[b]);
    if (!g_bar[b] || !g_bulk) { fprintf(stderr, "mock: out of memory\n"); return 1; }
    uint32_t x = 0x9e3779b9u * (uint32_t)(b + 1);
    for (uint64_t i = 0; i < BAR_SIZE[b] / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; memcpy(g_bar[b] + i * 4, &x, 4); }
  }
  int lis = tg_listen(path, 1);
  if (lis < 0) return 1;
  g_path = path;
  signal(SIGTERM, on_term);
  signal(SIGINT, on_term);
  fprintf(stderr, "mock: listening on %s\n", path);
  for (;;) {
    int fd = accept(lis, NULL, NULL);
    if (fd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; perror("mock: accept"); return 1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    fprintf(stderr, "mock: client connected\n");
    serve(fd);
    close(fd);
    fprintf(stderr, "mock: client disconnected (%lu short headers so far)\n", g_short_headers);
  }
}
