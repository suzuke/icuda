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

// Framing. A request is the header plus arg1 payload bytes for MMIO_WRITE, SYSMEM_WRITE and PROBE (server.c
// MMIO_WRITE recvall; serve.py SYSMEM_WRITE and PROBE), nothing for the rest.
static inline uint64_t tg_req_payload(const tg_req_t *q) {
  return (q->cmd == CMD_MMIO_WRITE || q->cmd == CMD_SYSMEM_WRITE || q->cmd == CMD_PROBE) ? q->arg1 : 0;
}
// MMIO_WRITE and SYSMEM_WRITE are posted: no reply ever (server.c `continue`s past send_response). Every other
// command, unknown ones included, gets exactly one reply.
static inline int tg_req_answered(uint8_t cmd) { return cmd != CMD_MMIO_WRITE && cmd != CMD_SYSMEM_WRITE; }
// The bytes after a reply header: on error resp0 bytes of message; on success the read length the request asked for
// (MMIO_READ, SYSMEM_READ), resp0 bytes (PROBE's device list, MAP_SYSMEM's page list), else nothing.
static inline uint64_t tg_resp_tail(uint8_t cmd, uint64_t req_arg1, const tg_resp_t *r) {
  if (r->status != 0) return r->resp0;
  if (cmd == CMD_MMIO_READ || cmd == CMD_SYSMEM_READ) return req_arg1;
  if (cmd == CMD_PROBE || cmd == CMD_MAP_SYSMEM) return r->resp0;
  return 0;
}
// Only a successful MAP_SYSMEM_FD reply carries a descriptor (server.c map_sysmem_fd + send_response(fd, &resp, shm_fd)).
static inline int tg_resp_has_fd(uint8_t cmd, const tg_resp_t *r) { return cmd == CMD_MAP_SYSMEM_FD && r->status == 0; }

// Nonzero when `path` names the real TinyGPU server's socket: ${TMPDIR}tinygpu.sock, or the same name in the user's
// Darwin temp directory whatever TMPDIR says, compared after resolving the directory (/var -> /private/var). A
// path whose directory cannot be resolved is compared as given.
int tg_is_real_socket(const char *path);
// Connect to a unix socket, refusing the real server's. -1 with a message on stderr on failure.
int tg_connect(const char *path);
// Bind and listen on a fresh unix socket (a stale socket file is unlinked first), refusing the real server's path.
int tg_listen(const char *path, int backlog);
// Ask for TG_SOCKBUF both ways, as the real client and server do; the kernel may refuse (kern.ipc.maxsockbuf).
void tg_sockbuf(int fd);
int tg_send_all(int fd, const void *buf, size_t len);
int tg_recv_all(int fd, void *buf, size_t len);   // 0 ok, -1 error or end of file
#endif
