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
// Test-only pipe: acknowledge the first successful DMA-map reply to the harness.
static int g_map_notify_fd = -1;
// MOCK_TG_VENDOR_DEVICE=V: config dword 0 (device << 16 | vendor) is V instead of 0x250410de, a GA106 RTX 3060 (a test
// shows another card this way).
// MOCK_TG_PCI_COMMAND=V: PCI_COMMAND starts as V instead of 0x0002 (a test sets bus master on this way, without a
// CFG_WRITE). MOCK_TG_FLIP_AFTER=N: once N requests have been read, PCI_COMMAND's bit 10 (interrupt disable)
// flips by itself, as if something else changed the card mid-run. Both are for robench's exit 3 and exit 4.
static unsigned long g_flip_after, g_nreq;
// MOCK_TG_BAR1_MB=N: BAR1 is N MB instead of 32 (test/conntest.c writes past 64 MB and reads it back)
// MOCK_TG_EXTRA_FD_AT=N: from the Nth accept on, the listening socket is held on one more descriptor (the card fault
//   test's pairing check (c), test/card/kill-client-test.sh: lsof shows the server's socket on 3 descriptors, not 2)
// MOCK_TG_WRITE_LAG_MS=N: wait N ms before reading each MMIO_WRITE payload, so a client stays inside that send
// MOCK_TG_NODRIVER=1: every session is server.c's with no driver (server.c:192-196): ONE recv of a request header,
// send_error's reply (status 1, resp0 = strlen, then the message, :84-88), and the session ends, anything else the
// client sent unread. MOCK_TG_NODRIVER_MS=N waits N ms between that recv and the reply.
// FAULT INJECTION, for test/conntest.c: MOCK_TG_FAULT=KIND acts on the MOCK_TG_FAULT_AT'th request of each session
// (1-based, every request counted; default 1), with MOCK_TG_FAULT_ARG as its number. None of these is something
// server.c does; each is a peer that breaks the contract, or a server that stalls, in one named way:
//   longerr    status 1 with an ARG-byte message (default 5000)        hugeerr   status 1, resp0 2^40, 64 bytes sent
//   short      5 bytes of the reply header, then silence                stall     no reply for ARG ms (0: never), then on
//   eof        the session ends right after the request is read         badstatus status 7
//   refuse     status 1 with no message, without applying the request; the session continues
//   split      the reply header in 5 + 12 bytes and the tail in thirds, 20 ms apart     (split, slowtail and slowread
//   slowtail   an MMIO_READ tail in ARG-byte pieces (default 4 KB), 1 ms apart         keep acting on every request
//   slowread   an MMIO_WRITE payload read the same way, and tails sent as slowtail      after the first one, too)
//   noread     stop reading for ARG ms (0: never), then on (the client's sends fill the socket and stop)
//   nofd       MAP_SYSMEM_FD status 0 without its descriptor            twofd     ...with two descriptors
//   fderr      a status-1 reply that carries a descriptor               fdcfg     a CFG_READ reply that carries one
//   mmiolen    MMIO_READ status 0 with resp0 = arg1 + 4, and that many bytes
//   dmasize    MAP_SYSMEM_FD status 0 with resp0 4 KB short of the size asked for (and of the buffer passed)
//   cfgwide    CFG_READ answered with a value wider than its size       unsolicited  an extra status-0 reply after it
//   cfgignore  a CFG_WRITE that covers PCI_COMMAND is answered status 0 and NOT applied (keeps acting on every request
//              after the first one); ARG writes are ignored, then they apply again (0: every one is ignored)
//   bmstuck    a CFG_WRITE that covers PCI_COMMAND and would clear bit 2 while it is set is answered status 0 and NOT
//              applied (keeps acting on every request after the first one): writes that turn bus mastering on, or
//              leave it as it is, apply. A card that will not stop mastering (test/card: icudad must go WEDGED)
//   liarefuse  server.c's refusal of the session (status 1, resp0 = length, the message) answering this request, and
//              the session goes on: a peer that is not server.c, which refuses only before a session's first reply
// MOCK_TG_FAULT2=KIND with MOCK_TG_FAULT2_AT: a second fault, acting once per session on that request only (any kind
// that does not keep acting), for a case that needs two.
// Each served request is also counted on stderr as "mock: served N" when MOCK_TG_TRACE=1.
//
// THE PANIC STAND-IN (test/owntest.c reads it): PCI_COMMAND is logged at start, after every CFG_WRITE that covers it,
// and when a session ends ("mock: PCI_COMMAND=0x...."). A session that ends with bit 2 set is logged as BUS MASTER ON:
// that is the moment a real card keeps up its DMA into memory the dext no longer maps, and macOS panics.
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
static int g_cold_reset; // opt-in offline model: a function reset tears the mock firmware region down
static int g_cold_stuck_once, g_cold_ignore_next, g_cold_pre_stuck_once, g_cold_pre_armed;
#define NODRIVER_MSG "Driver not available. Check: System Report > PCI for GPU, System Settings > Privacy & Security."

// MOCK_TG_KEEP_SOCK_ON_TERM=1 models the real TinyGPU server, observed on the card 2026-11-23 to leave its socket
// file behind when stopped with SIGTERM.
static int g_keep_sock_on_term;
static void on_term(int sig) { (void)sig; if (g_path && !g_keep_sock_on_term) unlink(g_path); _exit(0); }

static unsigned cmd_now(void) { uint16_t v; memcpy(&v, g_cfg + TG_PCI_COMMAND, 2); return v; }
static void log_cmd(const char *when) {
  unsigned v = cmd_now();
  fprintf(stderr, "mock: PCI_COMMAND=0x%04x %s%s\n", v, when,
          v & TG_PCI_COMMAND_MASTER ? " (bus master ON)" : " (bus master off)");
}
static unsigned long g_ignored;   // cfgignore: PCI_COMMAND writes ignored so far

// a reply header carrying npass descriptors (0-2); split: in 5 + 12 bytes, `gap_us` apart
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
// a tail in pieces: `pieces` of them (or `piece` bytes each when pieces is 0), gap_us apart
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

// one session; returns when the client goes or breaks the protocol
static void serve(int fd) {
  tg_sockbuf(fd);
  tg_req_t q;
  g_sreq = 0;
  if (g_nodriver) {   // server.c:192-196, as written: one recv, whatever it got, then send_error and return
    ssize_t n = recv(fd, &q, sizeof(q), 0);
    fprintf(stderr, "mock: NODRIVER: read %zd bytes of a request, refusing the session\n", n);
    if (g_nodriver_ms) usleep((useconds_t)(g_nodriver_ms * 1000));
    if (send_resp(fd, 1, strlen(NODRIVER_MSG), 0, -1) == 0) (void)!send(fd, NODRIVER_MSG, strlen(NODRIVER_MSG), 0);
    return;
  }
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
      continue;   // and the session goes on, as server.c's never does after its refusal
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
    // server.c:203-253, case for case; errors are status 1 with resp0 0 and no message, as server.c sends them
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
      if (q.arg0 < TG_PCI_COMMAND + 2 && q.arg0 + q.arg1 > TG_PCI_COMMAND) {   // covers PCI_COMMAND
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
      // what would hurt the real server, logged loudly and the session ended; a test checks none of it ever arrives
      if (q.bar >= 6) { fprintf(stderr, "mock: DANGER bar %u: server.c would index past g_bars\n", q.bar); rc = -1; break; }
      if (q.arg1 > BULK_MAX) { fprintf(stderr, "mock: DANGER length %#llx: server.c would overflow g_bulk_buf\n", (unsigned long long)q.arg1); rc = -1; break; }
      if (q.arg0 > UINT64_MAX - q.arg1) { fprintf(stderr, "mock: DANGER offset+length wraps: server.c validate_bar would pass it\n"); rc = -1; break; }
      if (q.cmd == CMD_MMIO_READ) {
        if (!bar_ok(q.bar, q.arg0, q.arg1)) { rc = send_resp(fd, 1, 0, 0, -1); break; }
        if (g_cold_pre_stuck_once && q.bar == 0 && q.arg0 == 0x001fa828) {
          g_cold_pre_armed = 1; g_cold_pre_stuck_once = 0;
        }
        const uint8_t *src = g_bar[q.bar] + q.arg0;
        if (f == F_MMIOLEN && q.arg1 + 4 <= BULK_MAX) {   // claims and sends 4 bytes more than asked for (from a scratch copy: maybe past the BAR)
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
    default: rc = send_resp(fd, 1, 0, 0, -1);   // server.c:249-252: nothing consumed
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
  // a fake card: the config space of a GA106 with memory decoding on and bus mastering off, BARs in a fixed pattern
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
  // MOCK_TG_EXTRA_FD_AT=N (the card fault test's pairing check (c)): from the Nth accept on, the listening socket is held
  // on a second descriptor as well, so lsof shows the server's socket once more than "listen + the client served".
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
