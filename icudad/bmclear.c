// icuda-bmclear: the one-shot bus-master clear, for the moment nothing holds the card's server session any more:
// icudad died (SIGKILL, a crash, or a stop past launchd's ExitTimeOut), or ended because the server ended its session.
// icuda-supervise runs it the moment icudad is gone (icudad/supervise.c); an operator may run it by hand.
//
//   icuda-bmclear (--sock PATH | --real) [--deadline-ms N] [--call-ms N]
//
// WHAT IT DOES, and nothing else: connect to the TinyGPU server's socket, CFG_READ PCI_COMMAND (offset 4, size 2),
// CFG_WRITE it back with bit 2 (bus master) cleared, CFG_READ it again; bit 2 must read clear. That is icudad's clear
// (icudad.c clear_bm), on a fresh session: the write is UNCONDITIONAL (the dext's TinyGPUDriver::Start_Impl turns bus
// mastering on by itself, TinyGPUDriver.cpp:57-60, so a read saying "off" a moment ago proves little), a read of 0xffff
// (no device answering config reads) writes nothing, and only the low 16 bits are ever written.
// It NEVER starts TinyGPU.app or any server, never kills or signals anything, never unlinks a socket, takes no lock and
// writes no file. Reviewed against macuda's tinynv-bmclear (cuda-shim/libtinynv/tools/tinynv_bmclear.c @ 4dfe821) and
// kept to its clear(): the server start, the flock (which existed only to keep two clears from starting two servers),
// --watch and the process scans are gone; its conditional write, its unchecked replies (one recv, MSG_WAITALL on an
// error message, no tg_resp_check), its unmasked write (audit L8) and its unbounded atof/atoi arguments are not
// carried over. The wire is common/tg_conn's: every reply checked by tg_resp_check, every wait under a deadline.
//
// THE SERVER IS ONE CLIENT AT A TIME (server.c serves one session, then accept()s the next; listen backlog 1, which on
// Darwin 24 holds exactly one connection waiting: a second connect is refused with ECONNREFUSED; measured). So:
//   - a refused connect (ECONNREFUSED) or a missing socket file (ENOENT) is tried again every 50 ms until the deadline:
//     the queue slot frees as soon as the server accepts whoever holds it, and a server tearing down a dead session
//     (the one icudad's death just ended) accepts the next only when that is done;
//   - a connect that succeeds proves nothing: it may be waiting in the queue behind another client being served. The
//     first request is the CFG_READ, and it may wait until the deadline (--deadline-ms, the whole run) for its answer.
//     Nothing is written until it is answered: an answer proves this connection is the session being served.
//   - after that, each call has --call-ms.
//   - giving up while queued closes the connection, but the server still holds it in its one queue slot until it
//     accepts it (and sees it closed): until then the next connect (icudad's restart, another clear) is refused.
//     Exit 4 says so.
//
// THE REAL SOCKET: --real is ${DARWIN_USER_TEMP_DIR}tinygpu.sock (confstr, not TMPDIR, so launchd's environment cannot
// move it); it, or a --sock naming it however spelt (tg_is_real_socket), needs ICUDA_BMCLEAR_REAL_OK=1, this tool's
// own opt-in (common/tg.h TG_REAL_BMCLEAR_ENV). Without it: exit 2, nothing connected.
//
// EXIT STATUS (each distinct; one line on stderr says which and why):
//   0   bus mastering read back off: PCI_COMMAND read, written without bit 2, read back with bit 2 clear
//   2   usage, or the real socket without ICUDA_BMCLEAR_REAL_OK=1: nothing connected
//   3   no connection within the deadline (no socket file, nothing listening, or the server's one queue slot stayed
//       full): nothing sent
//   4   connected, but not served within the deadline: the server is serving another client, still tearing down the
//       last session, or stuck. One CFG_READ was queued; nothing written. The closed connection holds the server's
//       queue slot until the server gets to it
//   5   the server refused the session (server.c with no driver, :192-196: its message is logged): nothing written
//   6   PCI_COMMAND reads 0xffff: the device does not answer config reads; nothing written
//   7   the read-back still has bit 2 set: the write did not take (the card, or something else, keeps it on)
//   8   served, then a call failed (status 1, a reply out of contract, the stream cut, the peer gone, a call past
//       --call-ms): the write may or may not have landed; bus mastering is NOT known to be off
//   124 the hard alarm (deadline + 2 x call + 3 s): a backstop that cannot fire while every wait has its deadline
// Defaults: --deadline-ms 20000 (macuda's watchdog gave a server tearing down a dead session 8 s for the first read
// and 10 s in all; this one also has to get through the queue), --call-ms 5000 (icudad's ICUDAD_CLEAR_MS).
#include "../common/tg_conn.h"
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { X_OK_OFF = 0, X_USAGE = 2, X_NOCONN = 3, X_QUEUED = 4, X_REFUSED = 5, X_NODEV = 6, X_STILL_ON = 7, X_FAILED = 8, X_ALARM = 124 };

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {   // one write per line
  char line[1024];
  int h = snprintf(line, sizeof(line), "icuda-bmclear[%d]: ", (int)getpid());
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line + h, sizeof(line) - (size_t)h - 1, fmt, ap);
  va_end(ap);
  size_t len = (size_t)h + (n < 0 ? 0 : (size_t)n < sizeof(line) - (size_t)h - 1 ? (size_t)n : sizeof(line) - (size_t)h - 2);
  line[len++] = '\n';
  (void)!write(2, line, len);
}
static void on_alarm(int sig) {
  (void)sig;
  static const char m[] = "icuda-bmclear: the hard alarm fired (deadline + 2 x call + 3 s); exiting 124 with nothing more sent\n";
  (void)!write(2, m, sizeof(m) - 1);
  _exit(X_ALARM);
}
static double ms_since(uint64_t t0) { return (double)(tg_now_ns() - t0) / 1e6; }
static uint64_t arg_ms(const char *name, const char *v) {
  char *end;
  errno = 0;
  unsigned long long x = strtoull(v, &end, 10);
  if (errno || !*v || *end || x < 1 || x > 600000ull) {
    fprintf(stderr, "icuda-bmclear: %s %s: want a whole number of milliseconds from 1 to 600000\n", name, v);
    exit(X_USAGE);
  }
  return (uint64_t)x;
}
static void usage(void) {
  fprintf(stderr, "usage: icuda-bmclear (--sock PATH | --real) [--deadline-ms N] [--call-ms N]\n"
                  "  --real: the user's ${DARWIN_USER_TEMP_DIR}tinygpu.sock; the real socket needs " TG_REAL_BMCLEAR_ENV "=1\n"
                  "  exit: 0 off and read back; 2 usage; 3 no connection; 4 not served (queued); 5 session refused;\n"
                  "        6 reads 0xffff; 7 still on; 8 a call failed after being served; 124 hard alarm\n");
  exit(X_USAGE);
}

static tg_conn_t g_c;   // static: the struct is large

// one CFG call on PCI_COMMAND; 0 / 1 / TG_E_*; *val gets a read's value; msg the error text of a status-1 reply
static int cfg(uint8_t cmd, uint64_t wval, uint64_t *val, uint64_t deadline, char *msg, size_t mcap) {
  tg_req_t q = {.cmd = cmd, .dev_id = 0, .bar = 0, .arg0 = TG_PCI_COMMAND, .arg1 = 2, .arg2 = wval};
  tg_resp_t r = {0};
  size_t tl = 0;
  msg[0] = 0;
  int rc = tg_call(&g_c, &q, &r, msg, mcap - 1, &tl, NULL, deadline);
  if (rc == 1) msg[tl < mcap ? tl : mcap - 1] = 0;
  if (val) *val = r.resp0;
  return rc;
}
static const char *conn_why(char *buf, size_t n) {
  char why[256];
  int st = tg_conn_state(&g_c, why, sizeof(why));
  snprintf(buf, n, "%s%s%s", tg_conn_state_name(st), *why ? ": " : "", why);
  return buf;
}

int main(int argc, char **argv) {
  const char *sock = NULL;
  int real = 0;
  uint64_t deadline_ms = 20000, call_ms = 5000;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--real")) real = 1;
    else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock = argv[++i];
    else if (!strcmp(argv[i], "--deadline-ms") && i + 1 < argc) deadline_ms = arg_ms("--deadline-ms", argv[++i]);
    else if (!strcmp(argv[i], "--call-ms") && i + 1 < argc) call_ms = arg_ms("--call-ms", argv[++i]);
    else usage();
  }
  char rpath[1024];
  if (real == (sock != NULL)) usage();   // exactly one of the two
  if (real) {
    if (tg_real_socket_path(rpath, sizeof(rpath))) { say("--real: confstr(_CS_DARWIN_USER_TEMP_DIR) gives no directory; nothing done"); return X_USAGE; }
    sock = rpath;
  }
  if (!*sock) usage();
  int is_real = tg_is_real_socket(sock);
  if (is_real && !tg_real_bmclear_ok()) {
    say("refusing: %s is the real TinyGPU server's socket and %s=1 is not set (this tool's own opt-in); nothing connected", sock, TG_REAL_BMCLEAR_ENV);
    return X_USAGE;
  }
  signal(SIGPIPE, SIG_IGN);   // and every socket has SO_NOSIGPIPE
  signal(SIGALRM, on_alarm);
  // the first read may take the whole deadline, then the write and the read-back their call_ms each: never cut those
  alarm((unsigned)((deadline_ms + 2 * call_ms + 999) / 1000 + 3));
  uint64_t t0 = tg_now_ns(), deadline = tg_deadline_ms(deadline_ms);
  say("clearing bus mastering through %s%s; deadline %llu ms, each call after the first %llu ms", sock, is_real ? " (the real server's socket)" : "",
      (unsigned long long)deadline_ms, (unsigned long long)call_ms);

  // connect: ECONNREFUSED (nothing listens, or the one queue slot is taken) and ENOENT (no socket yet) are tried again
  int fd = -1, err = 0, tries = 0, last = 0;
  for (;;) {
    tries++;
    fd = tg_connect_try(sock, is_real, &err);
    if (fd >= 0) break;
    last = err;
    int again = err == ECONNREFUSED || err == ENOENT || err == EAGAIN || err == ECONNRESET || err == EINTR;
    if (!again || tg_now_ns() >= deadline) {
      say("exit 3: no connection to %s after %d attempt(s) in %.0f ms (last: %s)%s; nothing sent", sock, tries, ms_since(t0), strerror(last),
          last == ECONNREFUSED ? ": nothing listens there, or the server's one queue slot stayed taken" : last == ENOENT ? ": no server socket" : "");
      return X_NOCONN;
    }
    usleep(50000);
  }
  tg_conn_init(&g_c, fd);   // SO_NOSIGPIPE, FD_CLOEXEC, O_NONBLOCK: the fd is the engine's from here
  say("connected after %d attempt(s), %.1f ms%s; a connect proves nothing (it may be queued), the first read's answer does",
      tries, ms_since(t0), tries > 1 ? " (refused or absent before)" : "");

  char msg[TG_MAX_ERRMSG + 1], why[400];
  uint64_t before = 0, after = 0, t1 = tg_now_ns();
  int rc = cfg(CMD_CFG_READ, 0, &before, deadline, msg, sizeof(msg));
  double m1 = ms_since(t1);
  if (rc == 1 && tg_conn_state(&g_c, NULL, 0) == TG_CONN_CLOSED) {
    say("exit 5: the server refused the session after %.1f ms (server.c:192-196, no driver): \"%s\"; nothing written", m1, msg);
    return X_REFUSED;
  }
  if (rc == TG_E_DEAD && tg_conn_state(&g_c, NULL, 0) == TG_CONN_LATE) {
    say("exit 4: connected, but the first read was not answered within the deadline (%.0f ms in all): the server is serving "
        "another client, still tearing down the last session, or stuck. Nothing written. This closed connection holds the "
        "server's one queue slot until the server accepts it: a connect before then is refused", ms_since(t0));
    return X_QUEUED;
  }
  if (rc) {
    say("exit 8: reading PCI_COMMAND failed after %.1f ms (rc %d, %s%s%s); nothing written", m1, rc, rc == 1 ? "status 1" : conn_why(why, sizeof(why)),
        *msg ? ": " : "", msg);
    return X_FAILED;
  }
  before &= 0xffff;
  say("served: PCI_COMMAND read 0x%04llx (%.1f ms, %.1f ms after the start): bus master %s", (unsigned long long)before, m1, ms_since(t0),
      before & TG_PCI_COMMAND_MASTER ? "ON" : "off");
  if (before == 0xffff) {
    say("exit 6: PCI_COMMAND reads 0xffff: the device does not answer config reads; writing would set every other bit; nothing written");
    return X_NODEV;
  }
  uint64_t w = before & ~(uint64_t)TG_PCI_COMMAND_MASTER & 0xffff;   // unconditional, 16 bits only
  t1 = tg_now_ns();
  rc = cfg(CMD_CFG_WRITE, w, NULL, tg_deadline_ms(call_ms), msg, sizeof(msg));
  double m2 = ms_since(t1);
  if (rc) {
    say("exit 8: writing PCI_COMMAND 0x%04llx failed after %.1f ms (rc %d, %s%s%s): bus mastering NOT known to be off", (unsigned long long)w, m2, rc,
        rc == 1 ? "status 1" : conn_why(why, sizeof(why)), *msg ? ": " : "", msg);
    return X_FAILED;
  }
  t1 = tg_now_ns();
  rc = cfg(CMD_CFG_READ, 0, &after, tg_deadline_ms(call_ms), msg, sizeof(msg));
  double m3 = ms_since(t1);
  if (rc) {
    say("exit 8: reading PCI_COMMAND back failed after %.1f ms (rc %d, %s%s%s): wrote 0x%04llx, bus mastering NOT known to be off", m3, rc,
        rc == 1 ? "status 1" : conn_why(why, sizeof(why)), *msg ? ": " : "", msg, (unsigned long long)w);
    return X_FAILED;
  }
  after &= 0xffff;
  if (after == 0xffff || (after & TG_PCI_COMMAND_MASTER)) {
    say("exit 7: PCI_COMMAND read 0x%04llx, wrote 0x%04llx (%.1f ms), read back 0x%04llx (%.1f ms): bit 2 STILL SET", (unsigned long long)before,
        (unsigned long long)w, m2, (unsigned long long)after, m3);
    return X_STILL_ON;
  }
  say("exit 0: PCI_COMMAND read 0x%04llx (%.1f ms), wrote 0x%04llx (%.1f ms), read back 0x%04llx (%.1f ms): bus master off; %.1f ms in all",
      (unsigned long long)before, m1, (unsigned long long)w, m2, (unsigned long long)after, m3, ms_since(t0));
  close(fd);
  return X_OK_OFF;
}
