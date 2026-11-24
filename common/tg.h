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


#define TG_MAX_PAYLOAD (64ull << 20)
#define TG_SOCKBUF (64 << 20)


#define TG_MAX_BARS 6

#define TG_MAX_ERRMSG 4096
// FRAMING, FROM server.c ONLY (macuda tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c, the server
// TinyGPU.app runs; its handle_client switch is server.c:203-253).

static inline int tg_cmd_known(uint8_t cmd) {
  return cmd == CMD_MAP_BAR || cmd == CMD_MAP_SYSMEM_FD || cmd == CMD_CFG_READ || cmd == CMD_CFG_WRITE ||
         cmd == CMD_RESET || cmd == CMD_MMIO_READ || cmd == CMD_MMIO_WRITE || cmd == CMD_RESIZE_BAR;
}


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


static inline int tg_cmd_readonly(uint8_t cmd) { return cmd == CMD_CFG_READ || cmd == CMD_MAP_BAR || cmd == CMD_MMIO_READ; }

#define TG_REAL_READONLY_ENV "ICUDAD_REAL_READONLY_OK"


#define TG_REAL_CARD_ENV "ICUDAD_REAL_CARD_OK"


#define TG_REAL_BMCLEAR_ENV "ICUDA_BMCLEAR_REAL_OK"

static inline int tg_req_answered(uint8_t cmd) { return cmd != CMD_MMIO_WRITE; }


static inline uint64_t tg_resp_tail(uint8_t cmd, uint64_t req_arg1, const tg_resp_t *r) {
  if (r->status != 0) return r->resp0;
  return cmd == CMD_MMIO_READ ? req_arg1 : 0;
}


// THE ONE VALIDATION every reply goes through, the counterpart of tg_req_check. Derived from server.c only
// (handle_client, server.c:185-253; the dext lines where server.c passes a value through).
#define TG_TAIL_UNKNOWN UINT64_MAX
#define TG_MAX_SYSMEM 128
enum { TG_RESP_OK = 0, TG_RESP_BAD = 1, TG_RESP_BROKEN = -1, TG_RESP_REFUSED = 2 };


static inline uint64_t tg_sysmem_size(uint64_t size) {
  uint64_t a = (size + 0xfff) & ~(uint64_t)0xfff;
  return a < 0x4000 ? 0x4000 : a;
}


static inline int tg_resp_refusal(const tg_resp_t *r) {
  return r->status == 1 && r->resp0 != 0 && r->resp0 <= TG_MAX_ERRMSG && r->resp1 == 0;
}
static inline int tg_resp_check(const tg_req_t *q, const tg_resp_t *r, int first, uint64_t *tail, int *want_fd, const char **why) {
  *want_fd = 0;
  *why = "";

  if (r->status != 0) *tail = r->resp0 <= TG_MAX_ERRMSG ? r->resp0 : TG_TAIL_UNKNOWN;
  else *tail = q->cmd == CMD_MMIO_READ ? q->arg1 : 0;
  if (*tail == TG_TAIL_UNKNOWN) { *why = "an error message longer than TG_MAX_ERRMSG (server.c's one message is under 100 bytes, :195)"; return TG_RESP_BROKEN; }

  if (first && tg_resp_refusal(r)) { *why = "server.c refused the session: its one error message, on the first request (:192-196)"; return TG_RESP_REFUSED; }
  if (!tg_req_answered(q->cmd)) { *why = "a reply to a posted MMIO_WRITE (server.c:243-247 answers none)"; return TG_RESP_BROKEN; }

  if (r->status > 1) { *why = "a status other than 0 or 1 (server.c sends no other)"; return TG_RESP_BROKEN; }
  if (r->status == 1) {


    if (r->resp0 != 0 && !first) { *why = "an error message on a request other than the session's first (server.c sends one only at :192-196)"; return TG_RESP_BROKEN; }
    if (r->resp1 != 0) { *why = "an error reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }

    if (q->cmd == CMD_RESIZE_BAR) { *why = "status 1 for RESIZE_BAR (server.c:228-229 always answers status 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  }
  switch (q->cmd) {
  case CMD_MAP_BAR:

    if (q->bar >= TG_MAX_BARS) { *why = "status 0 for MAP_BAR of a BAR >= 6 (map_bar fails it, server.c:122, :206)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_MAP_SYSMEM_FD:
    *want_fd = 1;
    if (r->resp0 != tg_sysmem_size(q->arg0)) { *why = "a DMA size other than server.c's rounding of the size asked for (:136-138, :156)"; return TG_RESP_BAD; }
    if (r->resp1 >= TG_MAX_SYSMEM) { *why = "a DMA index past server.c's MAX_SYSMEM (:130)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_CFG_READ: {

    uint32_t sz = (uint32_t)q->arg1;
    uint64_t max = sz == 1 ? 0xffu : sz == 2 ? 0xffffu : sz == 4 ? 0xffffffffu : 0;
    if (r->resp0 > max) { *why = "a config value wider than the size read (TinyGPUDriver.cpp:159-177)"; return TG_RESP_BAD; }
    if (r->resp1 != 0) { *why = "a CFG_READ reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  }
  case CMD_CFG_WRITE: case CMD_RESET: case CMD_RESIZE_BAR:
    if (r->resp0 != 0 || r->resp1 != 0) { *why = "a status-only reply with resp0 or resp1 set (server.c leaves both 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  case CMD_MMIO_READ:
    if (r->resp0 != q->arg1) { *why = "an MMIO_READ reply whose length is not the length asked for (server.c:238)"; return TG_RESP_BROKEN; }
    if (r->resp1 != 0) { *why = "an MMIO_READ reply with resp1 set (server.c leaves it 0)"; return TG_RESP_BAD; }
    return TG_RESP_OK;
  default:
    *why = "status 0 for a command server.c does not handle (:249-250 answers status 1)";
    return TG_RESP_BROKEN;
  }
}


int tg_is_real_socket(const char *path);

int tg_connect(const char *path);


int tg_real_readonly_ok(int readonly);


int tg_real_card_ok(int card);
int tg_connect_unguarded(const char *path);


int tg_real_bmclear_ok(void);


int tg_real_socket_path(char *out, size_t n);


int tg_connect_try(const char *path, int allow_real, int *err);

int tg_listen(const char *path, int backlog);

void tg_sockbuf(int fd);
int tg_send_all(int fd, const void *buf, size_t len);
int tg_recv_all(int fd, void *buf, size_t len);
#endif
