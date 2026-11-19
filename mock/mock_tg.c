// A stand-in for the TinyGPU server, for phase 0: no card, no IOKit. It speaks the protocol of server.c (macuda
// tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c) and answers every command at once from memory: a
// 4 KB config space, two BARs, and shared-memory DMA buffers handed over as real fds. Where server.c does not
// implement a command (PROBE, MAP_SYSMEM, SYSMEM_READ/WRITE, PING) this follows tinygrad's TCP server,
// extra/remote/serve.py, so every command has an answer and the proxy can be checked against all of them.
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
static int send_err(int fd, const char *m) {
  if (send_resp(fd, 1, strlen(m), 0, -1)) return -1;
  return tg_send_all(fd, m, strlen(m));
}

static int bar_ok(uint32_t bar, uint64_t off, uint64_t len) {
  return bar < 2 && len <= BULK_MAX && off <= BAR_SIZE[bar] && len <= BAR_SIZE[bar] - off;
}
static int sys_ok(uint32_t idx, uint64_t off, uint64_t len) {
  return idx < (uint32_t)g_nsys && off <= g_sys[idx].size && len <= g_sys[idx].size - off && len <= BULK_MAX;
}

static int map_sysmem_fd(int fd, uint64_t size) {
  if (g_nsys >= MAX_SYSMEM) return send_resp(fd, 1, 0, 0, -1);   // server.c: status 1, no message
  size_t sz = (size + 0xfff) & ~(size_t)0xfff;
  if (sz < 0x4000) sz = 0x4000;
  char name[64];
  snprintf(name, sizeof(name), "/icuda_mock_%d_%d", (int)getpid(), g_nsys);
  shm_unlink(name);
  int sfd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (sfd < 0) return send_err(fd, "shm_open failed");
  shm_unlink(name);   // the fd keeps it; nothing is left behind by a killed mock
  uint8_t *va = MAP_FAILED;
  if (ftruncate(sfd, (off_t)sz) == 0) va = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
  if (va == MAP_FAILED) { close(sfd); return send_err(fd, "shm sizing failed"); }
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

static int map_sysmem(int fd, uint64_t size) {
  if (g_nsys >= MAX_SYSMEM) return send_err(fd, "too many sysmem mappings");
  size_t sz = (size + 0xfff) & ~(size_t)0xfff;
  if (!sz) sz = 0x1000;
  uint8_t *va = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (va == MAP_FAILED) return send_err(fd, "mmap failed");
  size_t np = sz / 0x1000;
  uint64_t *pages = malloc(np * 8);
  for (size_t i = 0; i < np; i++) pages[i] = 0x900000000ull + (uint64_t)g_nsys * 0x10000000ull + i * 0x1000;
  g_sys[g_nsys].va = va;
  g_sys[g_nsys].size = sz;
  int idx = g_nsys++;
  int rc = send_resp(fd, 0, np * 8, (uint64_t)idx, -1) || tg_send_all(fd, pages, np * 8);
  free(pages);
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
    if (g_trace)
      fprintf(stderr, "mock: req cmd=%u bar=%u off=%#llx len=%llu\n", q.cmd, q.bar, (unsigned long long)q.arg0, (unsigned long long)q.arg1);
    int rc = 0;
    switch (q.cmd) {
    case CMD_PING: case CMD_RESIZE_BAR: case CMD_RESET: rc = send_resp(fd, 0, 0, 0, -1); break;
    case CMD_PROBE: {
      if (q.arg1 > BULK_MAX || tg_recv_all(fd, g_bulk, q.arg1)) { rc = -1; break; }
      static const char devs[] = "mock-tinygpu:0";
      rc = send_resp(fd, 0, sizeof(devs) - 1, 1, -1) || tg_send_all(fd, devs, sizeof(devs) - 1);
      break;
    }
    case CMD_MAP_BAR:
      rc = q.bar < 2 ? send_resp(fd, 0, 0x100000000ull * (q.bar + 1), BAR_SIZE[q.bar], -1) : send_resp(fd, 1, 0, 0, -1);
      break;
    case CMD_MAP_SYSMEM_FD: rc = map_sysmem_fd(fd, q.arg0); break;
    case CMD_MAP_SYSMEM: rc = map_sysmem(fd, q.arg0); break;
    case CMD_CFG_READ:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4)) rc = send_err(fd, "bad config read");
      else rc = send_resp(fd, 0, cfg_get(q.arg0, q.arg1), 0, -1);
      break;
    case CMD_CFG_WRITE:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4) || q.arg0 + q.arg1 > CFG_SIZE) { rc = send_err(fd, "bad config write"); break; }
      memcpy(g_cfg + q.arg0, &q.arg2, q.arg1);
      rc = send_resp(fd, 0, 0, 0, -1);
      break;
    case CMD_MMIO_READ:
      // server.c answers a bad range with status 1 and no message; a message is sent here so the error tail is framed too
      if (!bar_ok(q.bar, q.arg0, q.arg1)) { rc = send_err(fd, "mmio read outside the bar"); break; }
      rc = send_resp(fd, 0, q.arg1, 0, -1) || tg_send_all(fd, g_bar[q.bar] + q.arg0, q.arg1);
      break;
    case CMD_MMIO_WRITE:
      if (q.arg1 > BULK_MAX || tg_recv_all(fd, g_bulk, q.arg1)) { rc = -1; break; }
      if (bar_ok(q.bar, q.arg0, q.arg1)) memcpy(g_bar[q.bar] + q.arg0, g_bulk, q.arg1);
      break;
    case CMD_SYSMEM_READ:
      if (!sys_ok(q.bar, q.arg0, q.arg1)) { rc = send_err(fd, "sysmem read outside the mapping"); break; }
      rc = send_resp(fd, 0, q.arg1, 0, -1) || tg_send_all(fd, g_sys[q.bar].va + q.arg0, q.arg1);
      break;
    case CMD_SYSMEM_WRITE:
      if (q.arg1 > BULK_MAX || tg_recv_all(fd, g_bulk, q.arg1)) { rc = -1; break; }
      if (sys_ok(q.bar, q.arg0, q.arg1)) memcpy(g_sys[q.bar].va + q.arg0, g_bulk, q.arg1);
      break;
    default: {
      char m[64];
      snprintf(m, sizeof(m), "unknown command %u", q.cmd);
      rc = send_err(fd, m);
    }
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
  uint32_t id = 0x250410de, cmd = 0x0002;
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
