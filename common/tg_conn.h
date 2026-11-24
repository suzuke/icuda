


#ifndef ICUDA_TG_CONN_H
#define ICUDA_TG_CONN_H
#include "tg.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>


enum {
  TG_CONN_OK = 0,
  TG_CONN_LATE,

  TG_CONN_DESYNC,

  TG_CONN_PEER,

  TG_CONN_BROKEN,

  TG_CONN_CLOSED,


};
const char *tg_conn_state_name(int state);


enum {
  TG_E_DEAD = -1,
  TG_E_INVAL = -2,


  TG_E_BUSY = -3,
  TG_E_FULL = -4,
};

#define TG_OWED_MAX 256
#define TG_PIPE_SLOTS 64
#define TG_RX_FDS 4

typedef struct { uint64_t seq; } tg_tok_t;

typedef struct tg_conn tg_conn_t;


uint64_t tg_now_ns(void);
uint64_t tg_deadline_ms(uint64_t ms);


void tg_conn_init(tg_conn_t *c, int fd);
int tg_conn_fd(const tg_conn_t *c);


void tg_conn_set_stop(tg_conn_t *c, const _Atomic int *flag);


void tg_conn_set_cut(tg_conn_t *c, int fd);


int tg_conn_state(tg_conn_t *c, char *why, size_t n);


typedef struct {
  int state;
  uint32_t owed;

  int send_partial;
  tg_req_t send_req;
  uint64_t send_left;
  uint64_t send_payload_left;
  uint64_t recv_have;
  uint64_t recv_left;
  int drainable;

  uint64_t eintr;
} tg_progress_t;
int tg_conn_progress(tg_conn_t *c, tg_progress_t *p);


int tg_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out,
            uint64_t deadline);


int tg_mmio_write(tg_conn_t *c, uint32_t bar, uint64_t off, const void *src, uint64_t len, uint64_t *sent, uint64_t deadline);

int tg_mmio_read(tg_conn_t *c, uint32_t bar, uint64_t off, void *dst, uint64_t len, uint64_t deadline);


int tg_read_issue(tg_conn_t *c, uint32_t bar, uint64_t off, uint32_t len, tg_tok_t *tok, uint64_t deadline);
int tg_read_take(tg_conn_t *c, tg_tok_t tok, void *dst, uint32_t len, uint64_t deadline);


int tg_conn_drain(tg_conn_t *c, const void *payload, uint64_t plen, uint64_t deadline);


int tg_rescue_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, uint64_t deadline);


#define TG_BATCH_MAX 2048
#define TG_BATCH_N 64
int tg_send_batch(tg_conn_t *c, const tg_req_t *q, const void *const *payload, unsigned n, unsigned *sent, uint64_t deadline);


int tg_take_reply(tg_conn_t *c, tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out, uint64_t deadline);


typedef struct { tg_req_t q; tg_resp_t r; const uint8_t *tail; size_t tail_len; } tg_reply_t;
int tg_take_ready(tg_conn_t *c, tg_reply_t *out, unsigned max, uint8_t *buf, size_t cap);


struct tg_owed { tg_req_t q; uint64_t seq; uint8_t kind, first; _Atomic int dead; };
struct tg_slot { _Atomic int st; uint64_t seq; uint32_t len; uint8_t status; uint8_t val[8]; };
struct tg_conn {
  int fd;
  _Atomic int state, claimed, drainable;
  char why[256];
  _Atomic int send_busy, recv_busy;
  _Atomic uint32_t owed;
  _Atomic uint64_t n_eintr;
  struct tg_owed ring[TG_OWED_MAX];
  _Atomic uint64_t head, tail;
  struct tg_slot slots[TG_PIPE_SLOTS];

  uint64_t next_seq, next_rd;
  _Atomic int tx_partial;
  _Atomic int first_cmd;
  int tx_holds_rx;
  tg_req_t tx_q;
  uint64_t tx_hdr_sent, tx_pay_len, tx_pay_sent;

  uint8_t rx_hdr[sizeof(tg_resp_t)];
  uint64_t rx_have, rx_left;
  int rx_whole, rx_verdict, rx_want_fd, rx_fds[TG_RX_FDS], rx_nfds, rx_ctrunc;
  const char *rx_why;
  uint64_t rx_tail, rx_stored;
  uint64_t rx_idx;
  int rx_any;
  int rx_refused, rx_noentry;
  uint8_t rx_cmd;
  uint8_t rx_msg[TG_MAX_ERRMSG];

  int call_on, call_done, call_ok;
  uint64_t call_seq, call_stored;
  tg_resp_t *call_r;
  void *call_tail;
  size_t call_cap;
  int *call_fd;
  const _Atomic int *stop;
  int cut_on, cut_fd;
};
#endif
