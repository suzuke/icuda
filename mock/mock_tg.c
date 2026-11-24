


// It speaks the protocol of server.c (macuda
// tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c) and answers every command at once from memory: a
// 4 KB config space, two BARs, and shared-memory DMA buffers handed over as real fds.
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

static uint8_t g_cfg[CFG_SIZE];
static uint8_t *g_bar[2];
static uint8_t *g_bulk;
static struct { uint8_t *va; size_t size; } g_sys[MAX_SYSMEM];
static int g_nsys;
static unsigned long g_short_headers;
static const char *g_path;


static int g_split;

static int g_trace;

static int g_map_notify_fd = -1;


static unsigned long g_flip_after, g_nreq;


enum { F_NONE, F_LONGERR, F_HUGEERR, F_SHORT, F_STALL, F_EOF, F_BADSTATUS, F_SPLIT, F_SLOWTAIL, F_SLOWREAD, F_NOREAD,
       F_NOFD, F_TWOFD, F_FDERR, F_FDCFG, F_MMIOLEN, F_DMASIZE, F_CFGWIDE, F_UNSOLICITED, F_CFGIGNORE, F_LIAREFUSE, F_BMSTUCK, F_REFUSE };
static const char *const FAULT_NAMES[] = {"", "longerr", "hugeerr", "short", "stall", "eof", "badstatus", "split", "slowtail",
                                          "slowread", "noread", "nofd", "twofd", "fderr", "fdcfg", "mmiolen", "dmasize", "cfgwide",
                                          "unsolicited", "cfgignore", "liarefuse", "bmstuck", "refuse"};
static int g_fault, g_fault2;
static unsigned long g_fault_at = 1, g_fault_arg, g_sreq, g_fault2_at;
static uint64_t g_bar_size[2] = {16u << 20, 32u << 20};
static unsigned long g_write_lag_ms, g_nodriver_ms;
static int g_nodriver;
static int g_cold_reset;
static int g_cold_stuck_once, g_cold_ignore_next, g_cold_pre_stuck_once, g_cold_pre_armed;
#define NODRIVER_MSG "Driver not available. Check: System Report > PCI for GPU, System Settings > Privacy & Security."


static int g_keep_sock_on_term;
static void on_term(int sig) { (void)sig; if (g_path && !g_keep_sock_on_term) unlink(g_path); _exit(0); }

static unsigned cmd_now(void) { uint16_t v; memcpy(&v, g_cfg + TG_PCI_COMMAND, 2); return v; }
static void log_cmd(const char *when) {
  unsigned v = cmd_now();
  fprintf(stderr, "mock: PCI_COMMAND=0x%04x %s%s\n", v, when,
          v & TG_PCI_COMMAND_MASTER ? " (bus master ON)" : " (bus master off)");
}
static unsigned long g_ignored;


static int send_resp_n(int fd, uint8_t status, uint64_t r0, uint64_t r1, const int *pass, int npass, int split, int gap_us) {
  tg_resp_t r = {.status = status, .resp0 = r0, .resp1 = r1};
  char cbuf[CMSG_SPACE(2 * sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  struct iovec iov = {.iov_base = &r, .iov_len = sizeof(r)};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  if (npass > 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = (socklen_t)CMSG_SPACE((size_t)npass * sizeof(int));
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = (socklen_t)CMSG_LEN((size_t)npass * sizeof(int));
    memcpy(CMSG_DATA(c), pass, (size_t)npass * sizeof(int));
  }
  if (!split) return sendmsg(fd, &msg, 0) == (ssize_t)sizeof(r) ? 0 : -1;
  iov.iov_len = 5;
  if (sendmsg(fd, &msg, 0) != 5) return -1;
  usleep((useconds_t)gap_us);
  return tg_send_all(fd, (uint8_t *)&r + 5, sizeof(r) - 5);
}
static int send_resp(int fd, uint8_t status, uint64_t r0, uint64_t r1, int pass_fd) {
  return send_resp_n(fd, status, r0, r1, &pass_fd, pass_fd >= 0, g_split, 2000);
}

static int send_slow(int fd, const uint8_t *p, size_t n, size_t piece, int pieces, int gap_us) {
  if (pieces > 0) piece = n / (size_t)pieces + 1;
  for (size_t off = 0; off < n; off += piece) {
    size_t k = n - off < piece ? n - off : piece;
    if (tg_send_all(fd, p + off, k)) return -1;
    if (off + k < n) usleep((useconds_t)gap_us);
  }
  return 0;
}
static void stall_ms(unsigned long ms) {
  if (!ms) for (;;) pause();
  usleep((useconds_t)(ms * 1000));
}

static int bar_ok(uint32_t bar, uint64_t off, uint64_t len) {
  return bar < 2 && len <= BULK_MAX && off <= g_bar_size[bar] && len <= g_bar_size[bar] - off;
}
static int map_sysmem_fd(int fd, uint64_t size, int fault) {
  if (g_nsys >= MAX_SYSMEM) return send_resp(fd, 1, 0, 0, -1);
  size_t sz = (size + 0xfff) & ~(size_t)0xfff;
  if (sz < 0x4000) sz = 0x4000;
  char name[64];
  snprintf(name, sizeof(name), "/icuda_mock_%d_%d", (int)getpid(), g_nsys);
  shm_unlink(name);
  int sfd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (sfd < 0) return send_resp(fd, 1, 0, 0, -1);
  shm_unlink(name);
  uint8_t *va = MAP_FAILED;
  if (ftruncate(sfd, (off_t)sz) == 0) va = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
  if (va == MAP_FAILED) { close(sfd); return send_resp(fd, 1, 0, 0, -1); }

  uint64_t table[4] = {0x800000000ull + (uint64_t)g_nsys * 0x10000000ull, sz, 0, 0};
  memcpy(va, table, sizeof(table));
  g_sys[g_nsys].va = va;
  g_sys[g_nsys].size = sz;
  int idx = g_nsys++;
  int rc;
  if (fault == F_NOFD) rc = send_resp(fd, 0, sz, (uint64_t)idx, -1);
  else if (fault == F_TWOFD) { int two[2] = {sfd, sfd}; rc = send_resp_n(fd, 0, sz, (uint64_t)idx, two, 2, 0, 0); }
  else if (fault == F_FDERR) rc = send_resp(fd, 1, 0, 0, sfd);
  else if (fault == F_DMASIZE) rc = send_resp(fd, 0, sz - 0x1000, (uint64_t)idx, sfd);
  else rc = send_resp(fd, 0, sz, (uint64_t)idx, sfd);
  if (rc == 0 && g_map_notify_fd >= 0) {
    char marker = 'M';
    if (write(g_map_notify_fd, &marker, 1) != 1) fprintf(stderr, "mock: MAP notify failed\n");
    close(g_map_notify_fd);
    g_map_notify_fd = -1;
  }
  close(sfd);
  return rc;
}

static uint64_t cfg_get(uint64_t off, uint64_t size) {
  uint64_t v = 0;
  if (off < CFG_SIZE && size <= 4 && off + size <= CFG_SIZE) memcpy(&v, g_cfg + off, size);
  return v;
}


static void serve(int fd) {
  tg_sockbuf(fd);
  tg_req_t q;
  g_sreq = 0;
  if (g_nodriver) {
    ssize_t n = recv(fd, &q, sizeof(q), 0);
    fprintf(stderr, "mock: NODRIVER: read %zd bytes of a request, refusing the session\n", n);
    if (g_nodriver_ms) usleep((useconds_t)(g_nodriver_ms * 1000));
    if (send_resp(fd, 1, strlen(NODRIVER_MSG), 0, -1) == 0) (void)!send(fd, NODRIVER_MSG, strlen(NODRIVER_MSG), 0);
    return;
  }
  for (;;) {
    ssize_t n = recv(fd, &q, sizeof(q), 0);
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
    ++g_sreq;
    int persistent = g_fault == F_SPLIT || g_fault == F_SLOWTAIL || g_fault == F_SLOWREAD || g_fault == F_CFGIGNORE || g_fault == F_BMSTUCK;
    int f = g_fault && (g_sreq == g_fault_at || (persistent && g_sreq > g_fault_at)) ? g_fault : F_NONE;
    if (!f && g_fault2 && g_sreq == g_fault2_at) {
      f = g_fault2;
      fprintf(stderr, "mock: FAULT2 %s on request %lu (cmd %u)\n", FAULT_NAMES[f], g_sreq, q.cmd);
    }
    if (f && g_sreq == g_fault_at) fprintf(stderr, "mock: FAULT %s on request %lu (cmd %u)\n", FAULT_NAMES[f], g_sreq, q.cmd);
    if (f == F_EOF) break;
    if (f == F_NOREAD) { stall_ms(g_fault_arg); f = F_NONE; }
    if (f == F_STALL) { stall_ms(g_fault_arg); f = F_NONE; }
    if (f == F_SHORT) { tg_resp_t r = {0}; if (send(fd, &r, 5, 0) != 5) break; stall_ms(0); }
    if (f == F_LIAREFUSE) {
      if (q.cmd == CMD_MMIO_WRITE && tg_recv_all(fd, g_bulk, q.arg1 <= BULK_MAX ? q.arg1 : 0)) break;
      if (send_resp(fd, 1, strlen(NODRIVER_MSG), 0, -1) || tg_send_all(fd, NODRIVER_MSG, strlen(NODRIVER_MSG))) break;
      continue;
    }
    if (f == F_REFUSE) {
      if (q.cmd == CMD_MMIO_WRITE && tg_recv_all(fd, g_bulk, q.arg1 <= BULK_MAX ? q.arg1 : 0)) break;
      if (send_resp(fd, 1, 0, 0, -1)) break;
      continue;
    }
    if (f == F_LONGERR || f == F_HUGEERR || f == F_BADSTATUS) {
      if (q.cmd == CMD_MMIO_WRITE && tg_recv_all(fd, g_bulk, q.arg1 <= BULK_MAX ? q.arg1 : 0)) break;
      static uint8_t msg[1 << 16];
      memset(msg, 'x', sizeof(msg));
      uint64_t len = f == F_LONGERR ? (g_fault_arg ? g_fault_arg : 5000) : f == F_HUGEERR ? 1ull << 40 : 0;
      if (send_resp(fd, f == F_BADSTATUS ? 7 : 1, len, 0, -1)) break;
      if (f != F_BADSTATUS && tg_send_all(fd, msg, f == F_HUGEERR ? 64 : (size_t)(len < sizeof(msg) ? len : sizeof(msg)))) break;
      continue;
    }
    int rc = 0;

    switch (q.cmd) {
    case CMD_RESIZE_BAR: rc = send_resp(fd, 0, 0, 0, -1); break;
    case CMD_RESET:
      if (g_cold_reset) { uint32_t zero = 0; memcpy(g_bar[0] + 0x001fa828, &zero, sizeof(zero)); }
      if (g_cold_stuck_once) {
        uint16_t command = (uint16_t)(cmd_now() | TG_PCI_COMMAND_MASTER);
        memcpy(g_cfg + TG_PCI_COMMAND, &command, sizeof(command));
        g_cold_ignore_next = 1; g_cold_stuck_once = 0;
        log_cmd("(mock reset forces bus master on once)");
      }
      rc = send_resp(fd, 0, 0, 0, -1); break;
    case CMD_MAP_BAR:
      rc = q.bar < 2 ? send_resp(fd, 0, 0x100000000ull * (q.bar + 1), g_bar_size[q.bar], -1) : send_resp(fd, 1, 0, 0, -1);
      break;
    case CMD_MAP_SYSMEM_FD: rc = map_sysmem_fd(fd, q.arg0, f); break;
    case CMD_CFG_READ:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4)) rc = send_resp(fd, 1, 0, 0, -1);
      else if (f == F_FDCFG) {
        int nul = open("/dev/null", O_RDONLY);
        rc = send_resp(fd, 0, cfg_get(q.arg0, q.arg1), 0, nul);
        if (nul >= 0) close(nul);
      } else if (f == F_CFGWIDE) rc = send_resp(fd, 0, 0x12345ull << (8 * q.arg1), 0, -1);
      else if (f == F_SPLIT) rc = send_resp_n(fd, 0, cfg_get(q.arg0, q.arg1), 0, NULL, 0, 1, 20000);
      else rc = send_resp(fd, 0, cfg_get(q.arg0, q.arg1), 0, -1);
      break;
    case CMD_CFG_WRITE:
      if (q.arg0 >= CFG_SIZE || (q.arg1 != 1 && q.arg1 != 2 && q.arg1 != 4) || q.arg0 + q.arg1 > CFG_SIZE) { rc = send_resp(fd, 1, 0, 0, -1); break; }
      if (q.arg0 < TG_PCI_COMMAND + 2 && q.arg0 + q.arg1 > TG_PCI_COMMAND) {
        if (g_cold_pre_armed) {
          uint16_t command = (uint16_t)(cmd_now() | TG_PCI_COMMAND_MASTER);
          memcpy(g_cfg + TG_PCI_COMMAND, &command, sizeof(command));
          g_cold_pre_armed = 0;
          log_cmd("(mock ignores one pre-reset command write)");
          rc = send_resp(fd, 0, 0, 0, -1);
          break;
        }
        if (g_cold_ignore_next) {
          g_cold_ignore_next = 0;
          log_cmd("(mock ignores one post-reset command write)");
          rc = send_resp(fd, 0, 0, 0, -1);
          break;
        }
        if (f == F_CFGIGNORE && (!g_fault_arg || g_ignored < g_fault_arg)) {
          g_ignored++;
          fprintf(stderr, "mock: FAULT cfgignore: CFG_WRITE %#llx at %#llx answered and NOT applied (%lu ignored)\n",
                  (unsigned long long)q.arg2, (unsigned long long)q.arg0, g_ignored);
          log_cmd("(write ignored)");
          rc = send_resp(fd, 0, 0, 0, -1);
          break;
        }
        uint8_t next[CFG_SIZE];
        memcpy(next, g_cfg, sizeof(next));
        memcpy(next + q.arg0, &q.arg2, q.arg1);
        uint16_t now, want;
        memcpy(&now, g_cfg + TG_PCI_COMMAND, 2);
        memcpy(&want, next + TG_PCI_COMMAND, 2);
        if (f == F_BMSTUCK && (now & TG_PCI_COMMAND_MASTER) && !(want & TG_PCI_COMMAND_MASTER)) {
          fprintf(stderr, "mock: FAULT bmstuck: CFG_WRITE %#llx at %#llx would clear bus mastering; answered and NOT applied\n",
                  (unsigned long long)q.arg2, (unsigned long long)q.arg0);
          log_cmd("(write ignored)");
          rc = send_resp(fd, 0, 0, 0, -1);
          break;
        }
        memcpy(g_cfg + q.arg0, &q.arg2, q.arg1);
        log_cmd("after CFG_WRITE");
      } else memcpy(g_cfg + q.arg0, &q.arg2, q.arg1);
      rc = send_resp(fd, 0, 0, 0, -1);
      break;
    case CMD_MMIO_READ: case CMD_MMIO_WRITE:

      if (q.bar >= 6) { fprintf(stderr, "mock: DANGER bar %u: server.c would index past g_bars\n", q.bar); rc = -1; break; }
      if (q.arg1 > BULK_MAX) { fprintf(stderr, "mock: DANGER length %#llx: server.c would overflow g_bulk_buf\n", (unsigned long long)q.arg1); rc = -1; break; }
      if (q.arg0 > UINT64_MAX - q.arg1) { fprintf(stderr, "mock: DANGER offset+length wraps: server.c validate_bar would pass it\n"); rc = -1; break; }
      if (q.cmd == CMD_MMIO_READ) {
        if (!bar_ok(q.bar, q.arg0, q.arg1)) { rc = send_resp(fd, 1, 0, 0, -1); break; }
        if (g_cold_pre_stuck_once && q.bar == 0 && q.arg0 == 0x001fa828) {
          g_cold_pre_armed = 1; g_cold_pre_stuck_once = 0;
        }
        const uint8_t *src = g_bar[q.bar] + q.arg0;
        if (f == F_MMIOLEN && q.arg1 + 4 <= BULK_MAX) {
          memcpy(g_bulk, src, q.arg1);
          memset(g_bulk + q.arg1, 0xee, 4);
          rc = send_resp(fd, 0, q.arg1 + 4, 0, -1) || tg_send_all(fd, g_bulk, q.arg1 + 4);
        } else if (f == F_SPLIT) rc = send_resp_n(fd, 0, q.arg1, 0, NULL, 0, 1, 20000) || send_slow(fd, src, q.arg1, 0, 3, 20000);
        else if (f == F_SLOWTAIL || f == F_SLOWREAD) rc = send_resp(fd, 0, q.arg1, 0, -1) || send_slow(fd, src, q.arg1, g_fault_arg ? g_fault_arg : 4096, 0, 1000);
        else rc = send_resp(fd, 0, q.arg1, 0, -1) || tg_send_all(fd, src, q.arg1);
      } else {
        if (g_write_lag_ms) usleep((useconds_t)(g_write_lag_ms * 1000));
        if (f == F_SLOWREAD) {
          for (uint64_t got = 0; got < q.arg1;) {
            size_t piece = g_fault_arg ? g_fault_arg : 4096;
            size_t k = q.arg1 - got < piece ? (size_t)(q.arg1 - got) : piece;
            if (tg_recv_all(fd, g_bulk + got, k)) { rc = -1; break; }
            got += k;
            usleep(1000);
          }
          if (rc) break;
        } else if (tg_recv_all(fd, g_bulk, q.arg1)) { rc = -1; break; }
        if (bar_ok(q.bar, q.arg0, q.arg1)) memcpy(g_bar[q.bar] + q.arg0, g_bulk, q.arg1);
      }
      break;
    default: rc = send_resp(fd, 1, 0, 0, -1);
    }
    if (!rc && f == F_UNSOLICITED) rc = send_resp(fd, 0, 0, 0, -1);
    if (g_trace) fprintf(stderr, "mock: served %lu\n", g_sreq);
    if (rc) break;
  }
  for (int i = 0; i < g_nsys; i++) munmap(g_sys[i].va, g_sys[i].size);
  g_nsys = 0;
  if (cmd_now() & TG_PCI_COMMAND_MASTER)
    fprintf(stderr, "mock: session end with PCI_COMMAND=0x%04x: BUS MASTER ON; a real card keeps up its DMA into unmapped memory here (panic)\n", cmd_now());
  log_cmd("at session end");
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
  const char *notify_fd = getenv("MOCK_TG_MAP_NOTIFY_FD");
  if (notify_fd) {
    char *end = NULL; long value = strtol(notify_fd, &end, 10);
    if (!*notify_fd || *end || value < 3 || value > 0x7fffffffL) return 2;
    g_map_notify_fd = (int)value;
  }
  g_split = getenv("MOCK_TG_SPLIT") && !strcmp(getenv("MOCK_TG_SPLIT"), "1");

  memset(g_cfg, 0, sizeof(g_cfg));
  uint32_t id = getenv("MOCK_TG_VENDOR_DEVICE") ? (uint32_t)strtoul(getenv("MOCK_TG_VENDOR_DEVICE"), NULL, 0) : 0x250410de, cmd = getenv("MOCK_TG_PCI_COMMAND") ? (uint32_t)strtoul(getenv("MOCK_TG_PCI_COMMAND"), NULL, 0) : 0x0002;
  g_flip_after = getenv("MOCK_TG_FLIP_AFTER") ? strtoul(getenv("MOCK_TG_FLIP_AFTER"), NULL, 0) : 0;
  g_write_lag_ms = getenv("MOCK_TG_WRITE_LAG_MS") ? strtoul(getenv("MOCK_TG_WRITE_LAG_MS"), NULL, 0) : 0;
  g_nodriver = getenv("MOCK_TG_NODRIVER") && !strcmp(getenv("MOCK_TG_NODRIVER"), "1");
  g_cold_reset = getenv("MOCK_TG_COLD_RESET") && !strcmp(getenv("MOCK_TG_COLD_RESET"), "1");
  g_cold_stuck_once = getenv("MOCK_TG_COLD_STUCK_ONCE") && !strcmp(getenv("MOCK_TG_COLD_STUCK_ONCE"), "1");
  g_cold_pre_stuck_once = getenv("MOCK_TG_COLD_PRE_STUCK_ONCE") && !strcmp(getenv("MOCK_TG_COLD_PRE_STUCK_ONCE"), "1");
  g_keep_sock_on_term = getenv("MOCK_TG_KEEP_SOCK_ON_TERM") && !strcmp(getenv("MOCK_TG_KEEP_SOCK_ON_TERM"), "1");
  g_nodriver_ms = getenv("MOCK_TG_NODRIVER_MS") ? strtoul(getenv("MOCK_TG_NODRIVER_MS"), NULL, 0) : 0;
  if (getenv("MOCK_TG_BAR1_MB")) g_bar_size[1] = (uint64_t)strtoul(getenv("MOCK_TG_BAR1_MB"), NULL, 0) << 20;
  const char *fk = getenv("MOCK_TG_FAULT");
  if (fk && *fk) {
    for (int k = 1; k < (int)(sizeof(FAULT_NAMES) / sizeof(FAULT_NAMES[0])); k++) if (!strcmp(fk, FAULT_NAMES[k])) g_fault = k;
    if (!g_fault) { fprintf(stderr, "mock: unknown MOCK_TG_FAULT %s\n", fk); return 2; }
    if (getenv("MOCK_TG_FAULT_AT")) g_fault_at = strtoul(getenv("MOCK_TG_FAULT_AT"), NULL, 0);
    if (getenv("MOCK_TG_FAULT_ARG")) g_fault_arg = strtoul(getenv("MOCK_TG_FAULT_ARG"), NULL, 0);
  }
  const char *fk2 = getenv("MOCK_TG_FAULT2");
  if (fk2 && *fk2) {
    for (int k = 1; k < (int)(sizeof(FAULT_NAMES) / sizeof(FAULT_NAMES[0])); k++) if (!strcmp(fk2, FAULT_NAMES[k])) g_fault2 = k;
    if (!g_fault2) { fprintf(stderr, "mock: unknown MOCK_TG_FAULT2 %s\n", fk2); return 2; }
    g_fault2_at = getenv("MOCK_TG_FAULT2_AT") ? strtoul(getenv("MOCK_TG_FAULT2_AT"), NULL, 0) : 1;
  }
  memcpy(g_cfg, &id, 4);
  memcpy(g_cfg + TG_PCI_COMMAND, &cmd, 2);
  g_bulk = malloc(BULK_MAX);
  for (int b = 0; b < 2; b++) {
    g_bar[b] = malloc(g_bar_size[b]);
    if (!g_bar[b] || !g_bulk) { fprintf(stderr, "mock: out of memory\n"); return 1; }
    uint32_t x = 0x9e3779b9u * (uint32_t)(b + 1);
    for (uint64_t i = 0; i < g_bar_size[b] / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; memcpy(g_bar[b] + i * 4, &x, 4); }
  }
  int lis = tg_listen(path, 1);
  if (lis < 0) return 1;


  unsigned long extra_at = getenv("MOCK_TG_EXTRA_FD_AT") ? strtoul(getenv("MOCK_TG_EXTRA_FD_AT"), NULL, 0) : 0, accepts = 0;
  g_path = path;
  signal(SIGTERM, on_term);
  signal(SIGINT, on_term);
  fprintf(stderr, "mock: listening on %s\n", path);
  log_cmd("at start");
  for (;;) {
    int fd = accept(lis, NULL, NULL);
    if (fd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; perror("mock: accept"); return 1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    fprintf(stderr, "mock: client connected\n");
    if (extra_at && ++accepts == extra_at) fprintf(stderr, "mock: MOCK_TG_EXTRA_FD_AT: listening socket also on fd %d\n", dup(lis));
    serve(fd);
    close(fd);
    fprintf(stderr, "mock: client disconnected (%lu short headers so far)\n", g_short_headers);
  }
}
