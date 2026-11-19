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

static inline int tg_req_answered(uint8_t cmd) { return cmd != CMD_MMIO_WRITE; }
// the bytes after a reply header, for a request tg_req_check passed (so req_arg1 <= TG_MAX_PAYLOAD)
static inline uint64_t tg_resp_tail(uint8_t cmd, uint64_t req_arg1, const tg_resp_t *r) {
  if (r->status != 0) return r->resp0;
  return cmd == CMD_MMIO_READ ? req_arg1 : 0;
}
static inline int tg_resp_has_fd(uint8_t cmd, const tg_resp_t *r) { return cmd == CMD_MAP_SYSMEM_FD && r->status == 0; }

// Nonzero when `path` names the real TinyGPU server's socket: ${TMPDIR}tinygpu.sock, or the same name in the user's
// Darwin temp directory whatever TMPDIR says. Compared as spelled, fully resolved (symlinks in every component,
// the last one included, /var -> /private/var), and by device and inode when both exist (hard links).
int tg_is_real_socket(const char *path);
// Connect to a unix socket, refusing the real server's. -1 with a message on stderr on failure.
int tg_connect(const char *path);
// 1 only when `readonly` is set AND TG_REAL_READONLY_ENV is exactly "1": the one condition under which the real
// server's socket may be connected to. Its two callers (icudad --readonly's upstream, robench) then use
// tg_connect_unguarded; nothing else does, and no listen path is ever let through.
int tg_real_readonly_ok(int readonly);
int tg_connect_unguarded(const char *path);
// Bind and listen on a fresh unix socket (a stale socket file is unlinked first), refusing the real server's path.
int tg_listen(const char *path, int backlog);
// Ask for TG_SOCKBUF both ways, as the real client and server do; the kernel may refuse (kern.ipc.maxsockbuf).
void tg_sockbuf(int fd);
int tg_send_all(int fd, const void *buf, size_t len);
int tg_recv_all(int fd, void *buf, size_t len);   // 0 ok, -1 error or end of file
#endif
