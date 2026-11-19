// A small TinyGPU client for the bench and the test, shaped like macuda's (pci_tinygpu.c rpc(), tg_wr32,
// tg_rd32_send): the header and the payload go in separate sends, an fd reply is ONE recvmsg that must be 17 bytes.
// Plus the process harness both use: a fresh /tmp directory, mocks and icudad started and stopped by pid.
#ifndef ICUDA_TGC_H
#define ICUDA_TGC_H
#include "tg.h"
#include <sys/types.h>

// One request, one reply. `payload` follows the header; the reply's tail (read data, list, or error message) lands in
// `tail` (up to cap bytes; *tail_len gets its length). fd_out non-NULL: the reply must carry a descriptor.
// 0 on a status-0 reply, 1 on an error reply (message in tail), -1 on a transport failure.
int tgc_rpc(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, const void *payload, size_t plen,
            tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out);
// A posted write (MMIO_WRITE / SYSMEM_WRITE): header, then payload, no reply.
int tgc_post(int fd, uint8_t cmd, uint32_t bar, uint64_t off, const void *data, size_t len);
// The split read: send the request now, take the reply later (tgc_take).
int tgc_send_req(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2);
int tgc_take(int fd, uint8_t cmd, uint64_t a1, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len);
// connect, retrying for up to ms while the socket is not there yet; with tgc_rcvtimeo_ms set, a read that waits
// longer than that fails (the test uses it so a hang fails a named check)
extern int tgc_rcvtimeo_ms;
int tgc_connect_wait(const char *path, int ms);

uint64_t tgc_now_ns(void);

// the harness
typedef struct { pid_t pid; char log[512]; } tgc_proc_t;
int tgc_mkdtemp(char *out, size_t n);   // a fresh /tmp/icuda-p0.XXXXXX
// start argv[0..] with stderr (and stdout) to `log`; 0 on success
int tgc_spawn(tgc_proc_t *p, const char *log, char *const argv[]);
int tgc_wait_path(const char *path, int ms);   // until the path exists (a socket file), then a breath for listen()
int tgc_wait_exit(tgc_proc_t *p, int ms, int *status);   // 1 exited (status filled), 0 still running
void tgc_stop(tgc_proc_t *p);   // SIGTERM, then SIGKILL; only ever our own child
int tgc_log_has(const char *log, const char *needle);
#endif
