// Wire structs and command numbers ported from macuda 523fe40 (cuda-shim/libtinynv/src/pci_tinygpu.c:67-76).
// The TinyGPU socket protocol as icudad, the mock and the test clients see it, plus the guard that keeps all of them
// off the real server's socket. Wire format: macuda cuda-shim/libtinynv/src/pci_tinygpu.c:68-76 (client) and
// tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c (the AF_UNIX server TinyGPU.app runs).
#ifndef ICUDA_TG_H
#define ICUDA_TG_H
#include <stddef.h>
#include <stdint.h>

enum {
  CMD_PROBE = 0, CMD_MAP_BAR, CMD_MAP_SYSMEM_FD, CMD_CFG_READ, CMD_CFG_WRITE, CMD_RESET,
  CMD_MMIO_READ, CMD_MMIO_WRITE, CMD_MAP_SYSMEM, CMD_SYSMEM_READ, CMD_SYSMEM_WRITE, CMD_RESIZE_BAR, CMD_PING,
};

#pragma pack(push, 1)
typedef struct { uint8_t cmd; uint32_t dev_id, bar; uint64_t arg0, arg1, arg2; } tg_req_t;
typedef struct { uint8_t status; uint64_t resp0, resp1; } tg_resp_t;
#pragma pack(pop)
_Static_assert(sizeof(tg_req_t) == 33, "request is 33 packed bytes");
_Static_assert(sizeof(tg_resp_t) == 17, "response is 17 packed bytes");

#define TG_PCI_COMMAND 0x04
#define TG_PCI_COMMAND_MASTER 0x4
// the largest payload a request may carry: server.c's BULK_BUF_SIZE (64 MB), which MMIO_WRITE's recvall fills
// without a bound check; macuda's tg_wr_block does not chunk, so this is the real limit
#define TG_MAX_PAYLOAD (64ull << 20)
#define TG_SOCKBUF (64 << 20)   // what pci_tinygpu.c:724-725 and server.c's handle_client both ask for

// FRAMING, FROM server.c ONLY (macuda tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c, the server
// TinyGPU.app runs; its handle_client switch is server.c:203-253). serve.py and the python client are not sources.
//   cmd                 request payload        reply                                        server.c
//   MAP_BAR (1)         none                   17 bytes                                     :205-207, sent at :252
//   MAP_SYSMEM_FD (2)   none                   17 bytes, + fd via SCM_RIGHTS on status 0    :209-214
//   CFG_READ (3)        none                   17 bytes                                     :216-220
//   CFG_WRITE (4)       none                   17 bytes                                     :222-226
//   RESET (5)           none                   17 bytes                                     :231-233
//   MMIO_READ (6)       none                   17 bytes, + arg1 bytes on status 0           :235-241
//   MMIO_WRITE (7)      arg1 bytes (recvall)   NONE: posted                                 :243-247
//   RESIZE_BAR (11)     none                   17 bytes                                     :228-229
//   anything else       NONE consumed          17 bytes, status 1, resp0 0                  :249-252
// An error reply carries resp0 bytes of message after it: only send_error does that (server.c:84-88, used once,
// :195, when the driver is unavailable); every other error has resp0 = 0. So "status != 0: resp0 bytes follow" holds.
#define TG_MAX_BARS 6           // server.c MAX_BARS; validate_bar takes `uint8_t bar` (server.c:167) but indexes
                                // g_bars[req.bar] with the full u32 (:237, :245), so bar >= 6 must never reach it
#define TG_MAX_ERRMSG 4096      // longer than any message server.c sends; a longer one means the stream is broken

static inline int tg_cmd_known(uint8_t cmd) {
  return cmd == CMD_MAP_BAR || cmd == CMD_MAP_SYSMEM_FD || cmd == CMD_CFG_READ || cmd == CMD_CFG_WRITE ||
         cmd == CMD_RESET || cmd == CMD_MMIO_READ || cmd == CMD_MMIO_WRITE || cmd == CMD_RESIZE_BAR;
}

// THE ONE VALIDATION every request goes through before any arithmetic on its fields.
//   TG_FORWARD  a whole, valid, allowlisted request: *payload is its payload length (<= TG_MAX_PAYLOAD, so
//               sizeof(tg_req_t) + *payload cannot overflow)
//   TG_UNKNOWN  a command server.c does not handle: answer status 1 locally, consume no payload, forward nothing
//   TG_REFUSE   a length or index that is out of range or would wrap: drop the client, forward nothing
// *why says which, for the log.
enum { TG_FORWARD = 0, TG_UNKNOWN = 1, TG_REFUSE = -1 };
static inline int tg_req_check(const tg_req_t *q, uint64_t *payload, const char **why) {
  *payload = 0;
  *why = "";
  if (!tg_cmd_known(q->cmd)) { *why = "a command server.c does not handle"; return TG_UNKNOWN; }
  if (q->cmd == CMD_MMIO_READ || q->cmd == CMD_MMIO_WRITE) {
    if (q->bar >= TG_MAX_BARS) { *why = "a BAR index server.c would read past g_bars with"; return TG_REFUSE; }
    if (q->arg1 > TG_MAX_PAYLOAD) { *why = "a length over server.c's 64 MB bulk buffer"; return TG_REFUSE; }
    if (q->arg0 > UINT64_MAX - q->arg1) { *why = "an offset + length that wraps (server.c validate_bar would pass it)"; return TG_REFUSE; }
    if (q->cmd == CMD_MMIO_WRITE) *payload = q->arg1;
  }
  if (q->cmd == CMD_MAP_SYSMEM_FD && q->arg0 > UINT64_MAX - 0xfff) {
    *why = "a DMA size whose page rounding wraps (server.c:137)";
    return TG_REFUSE;
  }
  return TG_FORWARD;
}
// THE READ-ONLY SET (icudad --readonly, and robench): the only commands that change nothing on the device.
//   CFG_READ   server.c:216-220 -> dext_rpc(0) -> TinyGPUDriverUserClient.cpp:105-119 -> TinyGPUDriver::CfgRead,
//              TinyGPUDriver.cpp:159-177: IOPCIDevice ConfigurationRead8/16/32 only
//   MAP_BAR    server.c:205-207 -> map_bar, server.c:121-127: one IOConnectMapMemory64 of the BAR into the server's
//              own task (mach_task_self()), no dext_rpc, no mmio_copy, nothing written to the device; the dext side,
//              CopyClientMemoryForType (TinyGPUDriverUserClient.cpp:167-176) -> TinyGPUDriver::MapBar
//              (TinyGPUDriver.cpp:95-103), is GetBARInfo + _CopyDeviceMemoryWithIndex: a descriptor, no write either.
//              The mapping is undone at session end by cleanup's IOConnectUnmapMemory64 (server.c:171-173).
//   MMIO_READ  server.c:235-241: mmio_copy FROM the mapped BAR into g_bulk_buf; a load from the device, no store to it
//              (a register whose read has side effects is the caller's business: robench reads only NV_PMC_BOOT_0)
// Everything else - CFG_WRITE, RESET, MMIO_WRITE, MAP_SYSMEM_FD (DMA), RESIZE_BAR, and every unknown command - is out.
static inline int tg_cmd_readonly(uint8_t cmd) { return cmd == CMD_CFG_READ || cmd == CMD_MAP_BAR || cmd == CMD_MMIO_READ; }
// The env var that, together with read-only mode, lets icudad's upstream (and robench) be the real server's socket.
#define TG_REAL_READONLY_ENV "ICUDAD_REAL_READONLY_OK"
// The env var that, together with icudad --card, lets icudad's upstream be the real server's socket with the FULL
// protocol (bus mastering, DMA): the card fault test only (test/card/kill-client.sh, owner present). Separate from
// the read-only one on purpose: neither opt-in stands in for the other.
#define TG_REAL_CARD_ENV "ICUDAD_REAL_CARD_OK"
// The env var that lets the one-shot bus-master clear (icudad/bmclear.c, icuda-bmclear) reach the real server's socket,
// and icuda-supervise run it there (phase 1). Its own opt-in, separate from the two above: none stands in for another.
#define TG_REAL_BMCLEAR_ENV "ICUDA_BMCLEAR_REAL_OK"

static inline int tg_req_answered(uint8_t cmd) { return cmd != CMD_MMIO_WRITE; }
// OLD (phase 0's test client, tgc.c, still uses it so the red tests can show the old behaviour): the bytes after a
// reply header, unbounded for an error reply. New code uses tg_resp_check below.
static inline uint64_t tg_resp_tail(uint8_t cmd, uint64_t req_arg1, const tg_resp_t *r) {
  if (r->status != 0) return r->resp0;
  return cmd == CMD_MMIO_READ ? req_arg1 : 0;
}

// THE ONE VALIDATION every reply goes through, the counterpart of tg_req_check. Derived from server.c only
// (handle_client, server.c:185-253; the dext lines where server.c passes a value through). q is the request the reply
// answers, as it was sent (it passed tg_req_check with TG_FORWARD); r is the 17-byte header. `first` is nonzero when
// q is the session's first request: the first message sent on the connection, posted or answered.
//   *tail     the bytes after the header, as server.c's framing implies them: an error's message (resp0 bytes,
//             send_error server.c:84-88), MMIO_READ's data (arg1 bytes, :240), otherwise none. TG_TAIL_UNKNOWN when
//             nothing implies a length: an error message longer than TG_MAX_ERRMSG. The next reply's start is lost.
//   *want_fd  1 when the reply must carry exactly one descriptor: MAP_SYSMEM_FD on status 0 (:211-212; *out_fd is set
//             only on success, :157). 0 when it must carry none: every other send_response passes -1 (:86; :212 with
//             shm_fd still -1 on failure; :239; :252). The descriptor arrives outside the bytes: the caller counts it.
// Returns:
//   TG_RESP_OK       in contract.
//   TG_RESP_REFUSED  server.c refusing the session (tg_resp_refusal, on the first request): the message is the tail,
//                    and the server ends the session after it. In contract, but nothing more will be answered.
//   TG_RESP_BAD      framed (*tail is known) but not what server.c sends for this request: the peer is not server.c.
//                    The stream is back on a message boundary once the tail is consumed.
//   TG_RESP_BROKEN   a header server.c never sends at all, or a tail whose length nothing implies: the reader is most
//                    likely not at a reply boundary. *tail is still what today's framing implies, or TG_TAIL_UNKNOWN.
// *why names the rule, for the log ("" only for TG_RESP_OK).
#define TG_TAIL_UNKNOWN UINT64_MAX
#define TG_MAX_SYSMEM 128       // server.c MAX_SYSMEM: map_sysmem_fd refuses past it (:130), so an index is below it
enum { TG_RESP_OK = 0, TG_RESP_BAD = 1, TG_RESP_BROKEN = -1, TG_RESP_REFUSED = 2 };
// server.c's allocation for a MAP_SYSMEM_FD of `size` bytes: page-aligned, at least 16 KB (server.c:136-138).
// Needs size <= UINT64_MAX - 0xfff, which tg_req_check guarantees.
static inline uint64_t tg_sysmem_size(uint64_t size) {
  uint64_t a = (size + 0xfff) & ~(uint64_t)0xfff;
  return a < 0x4000 ? 0x4000 : a;
}
// The shape of server.c's one error with a message. send_error (:84-88) is called once, at :192-196: when the
// driver cannot be opened, server.c does ONE recv of a request header (whatever its command, a posted MMIO_WRITE
// included, whose payload it never reads), sends status RESP_ERR = 1 (:32) with resp0 = strlen(msg) > 0 and resp1
// 0 (:85), then the message, and returns: the session ends. No other reply has status 1 and resp0 != 0 (below).
static inline int tg_resp_refusal(const tg_resp_t *r) {
  return r->status == 1 && r->resp0 != 0 && r->resp0 <= TG_MAX_ERRMSG && r->resp1 == 0;
}
static inline int tg_resp_check(const tg_req_t *q, const tg_resp_t *r, int first, uint64_t *tail, int *want_fd, const char **why) {
  *want_fd = 0;
  *why = "";
  // today's framing, whatever the verdict: status != 0 -> resp0 bytes of message (bounded), MMIO_READ -> arg1 bytes
  if (r->status != 0) *tail = r->resp0 <= TG_MAX_ERRMSG ? r->resp0 : TG_TAIL_UNKNOWN;
  else *tail = q->cmd == CMD_MMIO_READ ? q->arg1 : 0;
  if (*tail == TG_TAIL_UNKNOWN) { *why = "an error message longer than TG_MAX_ERRMSG (server.c's one message is under 100 bytes, :195)"; return TG_RESP_BROKEN; }
  // :192-196 answers the first request this way whatever its command, before the switch that tells them apart
  if (first && tg_resp_refusal(r)) { *why = "server.c refused the session: its one error message, on the first request (:192-196)"; return TG_RESP_REFUSED; }
  if (!tg_req_answered(q->cmd)) { *why = "a reply to a posted MMIO_WRITE (server.c:243-247 answers none)"; return TG_RESP_BROKEN; }
  // every status server.c sets is 0 or 1: :206, :211, :218, :224, :232, :236, :250, and send_error's RESP_ERR (:85)
  if (r->status > 1) { *why = "a status other than 0 or 1 (server.c sends no other)"; return TG_RESP_BROKEN; }
  if (r->status == 1) {
    // resp is zeroed per request (:202) and no failure path writes resp0 or resp1 (map_bar :122-123 and
    // map_sysmem_fd :130-164 return before touching resp; dext_rpc writes only resp0, and only on success, :116-117;
    // MMIO_READ's validate_bar failure and `default` set status alone, :236, :250). A message, resp0 != 0, comes only
    // from send_error, which answers only the first request (:192-196).
    if (r->resp0 != 0 && !first) { *why = "an error message on a request other than the session's first (server.c sends one only at :192-196)"; return TG_RESP_BROKEN; }
    if (r->resp1 != 0) { *why = "an error reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }
    // RESIZE_BAR's case is a bare `break` (:228-229): resp stays zeroed, status 0, always
    if (q->cmd == CMD_RESIZE_BAR) { *why = "status 1 for RESIZE_BAR (server.c:228-229 always answers status 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  }
  switch (q->cmd) {
  case CMD_MAP_BAR:   // :205-207, map_bar :121-127: resp0 is the server's own mapping address, resp1 the BAR size
    // map_bar returns -1 for bar >= MAX_BARS (:122) before mapping anything, which :206 turns into status 1
    if (q->bar >= TG_MAX_BARS) { *why = "status 0 for MAP_BAR of a BAR >= 6 (map_bar fails it, server.c:122, :206)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_MAP_SYSMEM_FD:   // :209-214, map_sysmem_fd :156: resp0 the allocation size, resp1 its index; one fd
    *want_fd = 1;
    if (r->resp0 != tg_sysmem_size(q->arg0)) { *why = "a DMA size other than server.c's rounding of the size asked for (:136-138, :156)"; return TG_RESP_BAD; }
    if (r->resp1 >= TG_MAX_SYSMEM) { *why = "a DMA index past server.c's MAX_SYSMEM (:130)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_CFG_READ: {   // :216-220: resp0 is the dext's uint32 `val`, 0 unless CfgRead filled it
    // (TinyGPUDriverUserClient.cpp:107-116: size truncated to uint32; TinyGPUDriver.cpp:159-177 fills 1, 2 or 4 bytes)
    uint32_t sz = (uint32_t)q->arg1;
    uint64_t max = sz == 1 ? 0xffu : sz == 2 ? 0xffffu : sz == 4 ? 0xffffffffu : 0;
    if (r->resp0 > max) { *why = "a config value wider than the size read (TinyGPUDriver.cpp:159-177)"; return TG_RESP_BAD; }
    if (r->resp1 != 0) { *why = "a CFG_READ reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  }
  case CMD_CFG_WRITE: case CMD_RESET: case CMD_RESIZE_BAR:   // :222-226, :231-233, :228-229: the status alone
    if (r->resp0 != 0 || r->resp1 != 0) { *why = "a status-only reply with resp0 or resp1 set (server.c leaves both 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_MMIO_READ:   // :235-241: resp0 = arg1 (:238), then arg1 bytes (:240)
    if (r->resp0 != q->arg1) { *why = "an MMIO_READ reply whose length is not the length asked for (server.c:238)"; return TG_RESP_BROKEN; }
    if (r->resp1 != 0) { *why = "an MMIO_READ reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  default:   // :249-250: server.c answers every other command with status 1
    *why = "status 0 for a command server.c does not handle (:249-250 answers status 1)";
    return TG_RESP_BROKEN;
  }
}

// Nonzero when `path` names the real TinyGPU server's socket: ${TMPDIR}tinygpu.sock, or the same name in the user's
// Darwin temp directory whatever TMPDIR says. Compared as spelled, fully resolved (symlinks in every component,
// the last one included, /var -> /private/var), and by device and inode when both exist (hard links).
int tg_is_real_socket(const char *path);
// Connect to a unix socket, refusing the real server's. -1 with a message on stderr on failure.
int tg_connect(const char *path);
// 1 only when `readonly` is set AND TG_REAL_READONLY_ENV is exactly "1": the one condition under which the real
// server's socket may be connected to. Its two callers (icudad --readonly's upstream, robench) then use
// tg_connect_unguarded; so does icudad --card's upstream under tg_real_card_ok. Nothing else does, and no listen path
// is ever let through.
int tg_real_readonly_ok(int readonly);
// 1 only when `card` is set AND TG_REAL_CARD_ENV is exactly "1": the one condition under which icudad's upstream may
// be the real server's socket with every command forwarded. Its one caller is icudad --card (which then uses
// tg_connect_unguarded for its upstream); the read-only env var does not count here, and no listen path is let through.
int tg_real_card_ok(int card);
int tg_connect_unguarded(const char *path);
// ---- added in phase 1 (ownership); nothing above changed ----
// 1 only when TG_REAL_BMCLEAR_ENV is exactly "1": the one condition under which icuda-bmclear may connect to the real
// server's socket (and icuda-supervise start on it). The other two env vars do not count here.
int tg_real_bmclear_ok(void);
// The real server's socket for this user, from confstr(_CS_DARWIN_USER_TEMP_DIR), whatever TMPDIR says (the directory
// the TinyGPU server's ${TMPDIR}tinygpu.sock lives in for a process of the user's session). 0, or -1 when confstr
// gives nothing or the path does not fit.
int tg_real_socket_path(char *out, size_t n);
// One connect, quietly: the fd (SO_NOSIGPIPE, tg_sockbuf, blocking), or -1 with *err set to why: the connect's errno
// (ECONNREFUSED: nothing listens, or the listener's queue is full; server.c listens with a backlog of 1, which on
// Darwin 24 holds exactly one connection waiting, and a waiting connection whose peer closed still holds it until
// accepted: measured), EPERM when path is the real server's socket and allow_real is 0, ENAMETOOLONG for a path that
// does not fit. Nothing is printed: the caller retries and reports.
int tg_connect_try(const char *path, int allow_real, int *err);
// Bind and listen on a fresh unix socket (a stale socket file is unlinked first), refusing the real server's path.
int tg_listen(const char *path, int backlog);
// Ask for TG_SOCKBUF both ways, as the real client and server do; the kernel may refuse (kern.ipc.maxsockbuf).
void tg_sockbuf(int fd);
int tg_send_all(int fd, const void *buf, size_t len);
int tg_recv_all(int fd, void *buf, size_t len);   // 0 ok, -1 error or end of file
#endif
