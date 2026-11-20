// THE stream engine for a TinyGPU socket: the one implementation of the wire that icudad, libicuda's TinyGPU backend
// and the bus-master-clear tool share (docs/audit/A-B-transport-teardown.md, "Interface recommendation"; findings C1
// (the desync part), H1, H2, H4, L1). Requests are validated by tg_req_check, replies by tg_resp_check (common/tg.h).
//
// Its rules:
//   - Every message goes whole or the connection latches. EINTR is retried, never reported.
//   - Every wait has an absolute deadline (tg_now_ns() clock). Work that needs no wait is done even past it.
//   - SIGPIPE is never raised: SO_NOSIGPIPE on the socket and MSG_NOSIGNAL on every send. A library cannot ignore
//     SIGPIPE for its host.
//   - Every descriptor it holds or receives is close-on-exec (macOS has no MSG_CMSG_CLOEXEC; it is set right after
//     recvmsg, the same accepted window as audit L17). It reads at most the bytes of the reply it is on, so a
//     descriptor is always attributed to the reply it came with, and checked against tg_resp_check's want_fd.
//     Extras, and any it cannot hand to a caller, are closed.
//   - Each 33-byte request header goes in one send(), never behind a payload. server.c reads a header with ONE recv()
//     and ends the session on a short one (server.c:201). With the send low-water mark pinned at 2048 bytes, a 33-byte
//     non-blocking send is all or nothing: with less space than that the kernel says EAGAIN.
//   - The first framing error, contract break or timeout LATCHES the connection: tg_conn_state() reports it from then
//     on, with its first cause, and no call clears it. Ordinary calls on a latched connection fail at once and touch
//     nothing.
//   - It NEVER closes the fd. That is the caller's decision: icudad must not close its upstream while bus mastering
//     may be on (design.zh-TW.md, decided 2). tg_conn_progress() says what is still in flight, tg_conn_drain()
//     brings a latched stream back to a message boundary when that is still possible, and tg_rescue_call() lets the
//     owner's bus-master clear run on it.
//   - Exclusion, not locking: the send half and the receive half each take an atomic busy flag for their whole
//     transfer. A second entrant, another thread or a signal handler interrupting the first, gets TG_E_BUSY and touches
//     nothing: audit C1, shapes 1 to 3. A call that needs both halves (tg_call) takes both. One thread may send while
//     another receives: a sender issuing split reads and posting writes beside a receiver taking them, as icudad's
//     two directions do. The queue of owed replies between them is single-producer, single-consumer and lock-free,
//     so no lock is held across a blocking call and nothing can deadlock a signal handler. One exception to "a
//     sender holds only the send half": a send that finds the peer gone (EPIPE, ECONNRESET, ENOTCONN) takes the
//     receive half for a moment when it is free, to read server.c's refusal of the session there (TG_CONN_CLOSED). A
//     receiver entering in that moment gets TG_E_BUSY.
//   - THE FD IS THE ENGINE'S. tg_conn_init sets O_NONBLOCK, which lives on the open file description: every dup and
//     forked copy shares it. Nothing else may read, write or change flags on the fd or any copy of it. Clearing
//     O_NONBLOCK would let a send block past every deadline (macOS ignores MSG_DONTWAIT on a unix socket's send), so
//     each call checks it on entry (one fcntl) and is refused with TG_E_INVAL, nothing sent and nothing latched, while
//     it is clear. That is a cheap tripwire for the contract, not a guarantee: a flag cleared mid-call is not seen.
//   - Never call into it from a signal handler. If one does, the busy flags make that fail safely while a transfer
//     is in flight. They do not make it async-signal-safe when nothing is.
#ifndef ICUDA_TG_CONN_H
#define ICUDA_TG_CONN_H
#include "tg.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// The sticky state: the FIRST thing that went wrong. Once it is not TG_CONN_OK it never changes.
enum {
  TG_CONN_OK = 0,
  TG_CONN_LATE,     // a deadline passed with the stream on a message boundary: nothing partly sent, no byte of a reply
                    // in hand. The stream is intact; the owed replies may still come (tg_conn_drain)
  TG_CONN_DESYNC,   // a deadline passed in the middle of a message: a request partly sent, or a reply partly received.
                    // The engine knows exactly where it stopped (tg_conn_progress), so a drain may still recover it
  TG_CONN_PEER,     // a whole reply that framed but broke the contract: tg_resp_check said BAD, or a descriptor was
                    // missing, extra or cut. The stream is on a boundary, but the peer is not server.c
  TG_CONN_BROKEN,   // framing lost for good: a header server.c never sends (tg_resp_check BROKEN), an error message with
                    // no plausible length, or a reply no request asked for. Nothing more can be read in step
  TG_CONN_CLOSED,   // end of file, or a socket error (ECONNRESET, EPIPE, EBADF): the peer is gone. Also server.c
                    // refusing the session (no driver, server.c:192-196): its one error message answers the first
                    // request, whatever it was, and the session ends. The cause then keeps that message.
};
const char *tg_conn_state_name(int state);

// What a call returns: 0 a status-0 reply (or a posted write sent whole), 1 a status-1 reply (the server said no;
// the stream is fine, unless the reply was server.c refusing the session: then the state is CLOSED), or one of these:
enum {
  TG_E_DEAD = -1,    // the connection is latched, now or before: tg_conn_state says why
  TG_E_INVAL = -2,   // refused here, nothing sent, not latched: a request tg_req_check does not pass, a buffer too
                     // small for the reply, a stale or reused token, a drain payload that is not the one cut, or
                     // the fd no longer O_NONBLOCK (see "THE FD IS THE ENGINE'S" above)
  TG_E_BUSY = -3,    // another thread, or a signal handler, is inside this half of the connection; nothing done
  TG_E_FULL = -4,    // too many replies owed, or too many split reads untaken; nothing sent
};

#define TG_OWED_MAX 256    // replies owed at once
#define TG_PIPE_SLOTS 64   // split reads issued and not yet taken
#define TG_RX_FDS 4        // descriptors one recvmsg can take; a fifth sets MSG_CTRUNC, which latches PEER

typedef struct { uint64_t seq; } tg_tok_t;   // a split read's token: a sequence number never reused, and its slot

typedef struct tg_conn tg_conn_t;

// Monotonic nanoseconds, and an absolute deadline ms from now.
uint64_t tg_now_ns(void);
uint64_t tg_deadline_ms(uint64_t ms);

// Wrap a connected stream socket. The fd stays the caller's: the engine never closes it. It sets SO_NOSIGPIPE,
// FD_CLOEXEC, a send low-water mark of 2048 bytes and O_NONBLOCK on it. O_NONBLOCK is on the open file description, so
// dups and forked copies share it: from then on the fd and every copy of it belong to the engine (the contract in
// the header comment). macOS ignores MSG_DONTWAIT on a unix socket's send: a full socket blocks the send (measured),
// which a deadline cannot bound, so the flag cannot be avoided. The struct is large (the owed queue); allocate it
// statically or on the heap.
void tg_conn_init(tg_conn_t *c, int fd);
int tg_conn_fd(const tg_conn_t *c);
// An optional stop flag, owned by the caller (NULL, the default, is none). It is read before EVERY send(2) the engine
// makes: once it is nonzero no new send starts, so no new message header (and no further piece of a payload) goes
// out; the connection latches BROKEN and the call returns TG_E_DEAD. A send already inside the kernel finishes. Meant
// for a crash handler on another thread: it sets the flag (one relaxed store, async-signal-safe) and the engine stops
// at its next send, without the handler touching the connection. Set it before the connection is shared.
void tg_conn_set_stop(tg_conn_t *c, const _Atomic int *flag);
// An optional cut descriptor, owned by the caller (-1, the default after tg_conn_init, is none): added in phase 1 for
// icudad's stop while WEDGED. While it is set, every wait the engine makes also polls fd for reading, and the wait ends
// when fd is readable exactly as when its deadline passes: the same latch (LATE on a message boundary, DESYNC
// mid-message; both still drainable), the same return. The engine never reads or drains fd; the caller does, and
// sets the cut again (or -1) before the next call. Nothing else changes: work that needs no wait is still done, and
// a send or receive already inside the kernel finishes. Race-free by construction: a byte written to the pipe before
// or during the poll is seen by it (a flag read before poll() would not be). Not for a connection shared between
// threads: set it only while one thread uses the connection.
void tg_conn_set_cut(tg_conn_t *c, int fd);

// The sticky state (TG_CONN_*), and when why is non-NULL, its first cause (empty while OK).
int tg_conn_state(tg_conn_t *c, char *why, size_t n);

// What is in flight, for the owner deciding whether it may clear bus mastering and close. Takes both halves:
// TG_E_BUSY while a call is running, 0 otherwise.
typedef struct {
  int state;                   // as tg_conn_state
  uint32_t owed;               // replies owed: requests that went out whole, or partly (they are answered once the rest
                               // goes), whose replies have not been read whole
  int send_partial;            // a request is partly sent: the stream to the peer is mid-message
  tg_req_t send_req;           // ...its header
  uint64_t send_left;          // ...bytes of it still to go, header bytes first
  uint64_t send_payload_left;  // ...of which payload: tg_conn_drain needs that message's payload again to finish it
  uint64_t recv_have;          // bytes of the current reply read so far (header and tail); 0 on a reply boundary
  uint64_t recv_left;          // bytes of it still to come; TG_TAIL_UNKNOWN while its header is not whole
  int drainable;               // 1: every message boundary is still known and the socket usable, so tg_conn_drain can
                               // bring the stream back to one. 0: BROKEN or CLOSED, for good
  uint64_t eintr;              // EINTRs retried so far (a statistic: the test proves a signal landed mid-transfer)
} tg_progress_t;
int tg_conn_progress(tg_conn_t *c, tg_progress_t *p);

// One request, one reply. q must pass tg_req_check (TG_FORWARD) and be answered (MMIO_WRITE goes through
// tg_mmio_write). Split reads issued before it are answered first; their values land in their tokens' slots.
//   tail, cap   the reply's tail: MMIO_READ data (cap must be >= arg1, or TG_E_INVAL with nothing sent), or an error's
//               message (truncated to cap; the rest is read and dropped). *tail_len gets the bytes stored.
//   fd_out      required for MAP_SYSMEM_FD, NULL otherwise: the one descriptor of a status-0 reply, close-on-exec.
//               -1 on anything else.
// The first call of a session may be answered by server.c's refusal (no driver, server.c:192-196): it returns 1 with
// the message as the tail, as any status-1 reply, and the state is CLOSED from then on, the message in its cause.
int tg_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out,
            uint64_t deadline);

// MMIO_WRITE of any length, posted (no reply). Split into messages of at most TG_MAX_PAYLOAD bytes (server.c's 64 MB
// g_bulk_buf, filled by recvall before any check, server.c:244: audit H4). The chunk size is a multiple of 4, so
// server.c's 32-bit mmio_copy stays word-wise across chunks. bar >= TG_MAX_BARS, or off + len wrapping, is refused
// before anything is sent. Takes the send half (and, only when a send finds the peer gone, the receive half for a
// moment: see "Exclusion" above), so the receive half (another thread's tg_read_take) can latch
// the connection while a write is in flight. The latch is checked before EVERY chunk: once latched, no further
// chunk starts. A chunk whose send began before the latch is finished, to keep the stream on a message boundary
// (that window cannot be closed without a lock across both halves). 0 only when every chunk went whole and nothing
// had latched by the end; otherwise TG_E_DEAD (or TG_E_INVAL / TG_E_BUSY with nothing sent).
//   *sent (may be NULL)  bytes of src that went out in WHOLE chunks: the next chunk starts at src + *sent. If a chunk
//                        was cut (progress.send_partial), it is that one: progress.send_req.arg0 == off + *sent, and
//                        tg_conn_drain needs its payload, src + *sent with plen == progress.send_req.arg1. The
//                        chunks after a cut or a latch are never sent; resending them is the owner's decision.
int tg_mmio_write(tg_conn_t *c, uint32_t bar, uint64_t off, const void *src, uint64_t len, uint64_t *sent, uint64_t deadline);
// MMIO_READ of any length into dst, in the same chunks, one round trip each. 0, 1 (a chunk was refused), or TG_E_*.
int tg_mmio_read(tg_conn_t *c, uint32_t bar, uint64_t off, void *dst, uint64_t len, uint64_t deadline);

// The split read, by token (audit L1: one pending slot per connection was the bug). tg_read_issue sends an MMIO_READ
// of 1 to 8 bytes now and returns its token. Writes posted after it run after it on the server, so its value is as of
// its send. tg_read_take returns that token's value, reading any earlier replies into their own slots first, in order.
// Each token is taken once: a second take, or a token never issued, is TG_E_INVAL. The issue takes the send half
// (with the exception under "Exclusion" above), the take the receive half. A take checks the latch before each reply it reads, so a latch from the send half on
// another thread stops it at the next reply boundary (TG_E_DEAD) instead of reading on.
int tg_read_issue(tg_conn_t *c, uint32_t bar, uint64_t off, uint32_t len, tg_tok_t *tok, uint64_t deadline);
int tg_read_take(tg_conn_t *c, tg_tok_t tok, void *dst, uint32_t len, uint64_t deadline);

// For the owner of a latched connection, before it clears bus mastering. It finishes a partly sent request and reads
// and drops every owed reply, closing any descriptors, until the stream is on a message boundary with nothing owed.
// That is 0, and the sticky state stays what it was. A cut request's header is the engine's own copy. A payload
// still owed must be that message's payload again: payload, plen are the whole payload of progress.send_req
// (plen == its arg1), or TG_E_INVAL. Only the length is checked: for a write cut in a later chunk, the owner must
// pass that chunk's bytes, src + (send_req.arg0 - off), which is src + *sent from tg_mmio_write; the chunks after it
// are never sent by the drain. TG_E_DEAD when the stream is not drainable, or another deadline passes:
// progress then says how far it got, and it may be called again. It never sends a request of its own.
int tg_conn_drain(tg_conn_t *c, const void *payload, uint64_t plen, uint64_t deadline);

// The owner's bus-master clear on a drained connection: one CFG_READ or CFG_WRITE, sent and answered even though the
// state is latched. Only on a boundary with nothing owed and nothing partly sent, which tg_conn_drain returning 0
// establishes; otherwise TG_E_INVAL. Ordinary calls stay refused. Its own timeout or bad reply updates the progress
// as any call does.
int tg_rescue_call(tg_conn_t *c, const tg_req_t *q, tg_resp_t *r, uint64_t deadline);

// ---- pipelining, for a forwarder (icudad): added in phase 1a step 2a; nothing above changed ----
// Several whole requests in ONE send() of at most TG_BATCH_MAX bytes. That is the send low-water mark tg_conn_init
// pins, so the kernel takes the send whole or refuses it (EAGAIN): server.c never sees part of a header (server.c:201).
// Each q[i] must pass tg_req_check (TG_FORWARD); payload[i] is its payload (MMIO_WRITE's arg1 bytes; NULL for none).
// Answered requests are queued as owed, in order, before anything is sent; their replies are taken, in the same
// order, by tg_take_reply. Takes the send half (with the exception under "Exclusion" above).
//   *sent (may be NULL)  requests that went out whole. On failure a request may be cut (progress.send_partial): it is
//                        q[*sent], and tg_conn_drain needs payload[*sent] again. Those after it never went out.
// 0 all sent whole; TG_E_INVAL (nothing sent: a request that does not pass, n 0 or over TG_BATCH_N, more than
// TG_BATCH_MAX bytes), TG_E_FULL (nothing sent: the owed queue cannot take them), TG_E_BUSY, or TG_E_DEAD.
#define TG_BATCH_MAX 2048
#define TG_BATCH_N 64
int tg_send_batch(tg_conn_t *c, const tg_req_t *q, const void *const *payload, unsigned n, unsigned *sent, uint64_t deadline);
// The reply at the head of the owed queue, which must be for a request tg_send_batch sent (TG_E_INVAL otherwise, or
// when nothing is owed): its request in *q, the reply in *r, its tail (MMIO_READ data, or an error's message, as in
// tg_call: cap must be >= arg1 for an MMIO_READ) and, for MAP_SYSMEM_FD, its descriptor in *fd_out (close-on-exec;
// -1 on anything else; fd_out must not be NULL then). Takes the receive half: a sender on another thread may go on
// sending. 0 / 1 / TG_E_* as tg_call; server.c's refusal of the session returns 1 with the state CLOSED. It has no
// O_NONBLOCK check: it only receives, and MSG_DONTWAIT bounds every receive (macOS ignores it only on send).
int tg_take_reply(tg_conn_t *c, tg_req_t *q, tg_resp_t *r, void *tail, size_t cap, size_t *tail_len, int *fd_out, uint64_t deadline);

// Every reply that is already whole in the socket, for the requests at the head of the owed queue, in ONE receive:
// one MSG_PEEK shows what is there, each reply is checked by tg_resp_check against its request, and then exactly
// those bytes are read, so the read never goes past the last of them. It stops before a reply it cannot hand out
// this way, which tg_take_reply then takes: a MAP_SYSMEM_FD (its descriptor is attributed by its own read), one not
// yet whole, one out of contract, and the session's first reply (server.c's refusal). out[i] gets each request, its
// reply and its tail (pointing into buf, cap bytes, which the peek and the read use). A descriptor on any of them,
// which none may carry, latches PEER after they are read whole (the stream is on a boundary); it is closed, and
// TG_E_DEAD returned. Takes the receive half. The number of replies taken (0: none yet; nothing touched), or TG_E_*.
typedef struct { tg_req_t q; tg_resp_t r; const uint8_t *tail; size_t tail_len; } tg_reply_t;
int tg_take_ready(tg_conn_t *c, tg_reply_t *out, unsigned max, uint8_t *buf, size_t cap);

// ---- the struct: fields are the engine's ----
struct tg_owed { tg_req_t q; uint64_t seq; uint8_t kind, first; _Atomic int dead; };
struct tg_slot { _Atomic int st; uint64_t seq; uint32_t len; uint8_t status; uint8_t val[8]; };
struct tg_conn {
  int fd;
  _Atomic int state, claimed, drainable;
  char why[256];
  _Atomic int send_busy, recv_busy;
  _Atomic uint32_t owed;
  _Atomic uint64_t n_eintr;
  struct tg_owed ring[TG_OWED_MAX];   // owed replies, in send order: [head, tail)
  _Atomic uint64_t head, tail;
  struct tg_slot slots[TG_PIPE_SLOTS];
  // the send half's (the sender only)
  uint64_t next_seq, next_rd;   // owed-queue sequence; split-read sequence (a token is next_rd << 6 | slot)
  _Atomic int tx_partial;
  _Atomic int first_cmd;   // the command of the session's first message (-1: none sent yet), for the refusal
  int tx_holds_rx;         // the sender holds the receive half too (tg_call and the like)
  tg_req_t tx_q;
  uint64_t tx_hdr_sent, tx_pay_len, tx_pay_sent;
  // the receive half's (the receiver only)
  uint8_t rx_hdr[sizeof(tg_resp_t)];
  uint64_t rx_have, rx_left;   // header bytes in hand; once it is whole, tail bytes still to come
  int rx_whole, rx_verdict, rx_want_fd, rx_fds[TG_RX_FDS], rx_nfds, rx_ctrunc;
  const char *rx_why;
  uint64_t rx_tail, rx_stored;   // the tail's length, bytes of it stored for the caller
  uint64_t rx_idx;               // the owed entry it answers
  int rx_any;                    // a reply header has been read: the session's first reply is behind us
  int rx_refused, rx_noentry;    // the reply is server.c's refusal; it answers a posted write, no owed entry
  uint8_t rx_cmd;                // the command it answers
  uint8_t rx_msg[TG_MAX_ERRMSG]; // the refusal's message
  // the call being answered (tg_call / tg_rescue_call), while it waits
  int call_on, call_done, call_ok;
  uint64_t call_seq, call_stored;
  tg_resp_t *call_r;
  void *call_tail;
  size_t call_cap;
  int *call_fd;
  const _Atomic int *stop;   // tg_conn_set_stop: the caller's flag, NULL for none
  int cut_on, cut_fd;        // tg_conn_set_cut: the caller's descriptor, when cut_on
};
#endif
