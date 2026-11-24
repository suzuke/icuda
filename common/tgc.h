// shaped like macuda's (pci_tinygpu.c rpc(), tg_wr32, tg_rd32_send)
#ifndef ICUDA_TGC_H
#define ICUDA_TGC_H
#include "tg.h"
#include <sys/types.h>


int tgc_rpc(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2, const void *payload, size_t plen,
            tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out);

int tgc_post(int fd, uint8_t cmd, uint32_t bar, uint64_t off, const void *data, size_t len);

int tgc_send_req(int fd, uint8_t cmd, uint32_t bar, uint64_t a0, uint64_t a1, uint64_t a2);
int tgc_take(int fd, uint8_t cmd, uint64_t a1, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len);


extern int tgc_rcvtimeo_ms;
int tgc_connect_wait(const char *path, int ms);

uint64_t tgc_now_ns(void);


typedef struct { pid_t pid; char log[512]; } tgc_proc_t;
int tgc_mkdtemp(char *out, size_t n);

int tgc_spawn(tgc_proc_t *p, const char *log, char *const argv[]);
int tgc_wait_path(const char *path, int ms);
int tgc_wait_exit(tgc_proc_t *p, int ms, int *status);
void tgc_stop(tgc_proc_t *p);
int tgc_log_has(const char *log, const char *needle);
#endif
