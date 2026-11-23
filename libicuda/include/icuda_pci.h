// libicuda's transport: the PCI boundary the driver (macuda's libtinynv, imported module by module) runs on.
// Reshaped from macuda 523fe40 cuda-shim/libtinynv/include/tinynv_pci.h per docs/audit/A-B-transport-teardown.md
// ("Interface recommendation"; findings M4, M5, M8, L1, L12, L13, H5). libicuda/docs/transport.md maps macuda's call
// sites onto it.
//
// THE RULES (carried by the code, not only by this comment):
//   - Every op returns a status. Nothing is void except icd_dma_free and icd_close, which release local memory only.
//   - Every op is bounds-checked before anything is sent, with overflow-safe arithmetic.
//   - Every blocking op has a deadline (the device's timeout_ms, plus time per MB for bulk transfers).
//   - LOST is latched and sticky, with its first cause: a timeout, a broken or out-of-contract stream, a peer that
//     went away, and also a driver bug caught here (an access outside its window, a misaligned device access, a
//     stale token, a signal handler re-entering the transport). Once latched, every op fails at once and touches nothing. The latch is how a
//     call site that ignores a status (the ~270 register accessors of libtinynv) still cannot carry on unnoticed.
//   - The transport is thread-safe: a session's ops are serialised by its own lock, held by each op for its own
//     duration only, which the op's deadline bounds. So the driver must not hold a lock of its own while it waits on
//     the card to finish something (a fence, a semaphore); transport calls themselves are bounded.
//   - A session never survives fork. A forked child's ops fail with ICD_EFORK without touching anything; the child's
//     copy of the session descriptor is closed in the child at fork (pthread_atfork), and its exit runs no teardown.
//   - The transport is never used from a signal handler. The crash path (icd_crash_install) only marks the process
//     crashed (which also stops any send in flight on another thread before its next send(2), so no new message
//     header leaves) and exits; the session's owner outside the process (icudad) clears bus mastering when the session ends.
//   - Recovery (rescue, watchdog) is NOT a device op: it belongs to the session's owner (icudad for TinyGPU).
#ifndef ICUDA_PCI_H
#define ICUDA_PCI_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#define ICD_MAX_BARS 6
#define ICD_CFG_SIZE 4096                    // PCIe config space
#define ICD_DMA_MAX (1ull << 32)             // one host DMA buffer, at most
#define ICD_TIMEOUT_DEFAULT_MS 10000u        // a round trip's deadline unless ICUDA_TIMEOUT_MS or icd_set_timeout says
#define ICD_TIMEOUT_MS_PER_MB 50u            // added per MB of a bulk transfer

// ---- statuses: what every op returns ----
enum {
  ICD_OK = 0,
  ICD_REFUSED = 1,   // the device side answered "no" (a status-1 reply): nothing latched, the session is intact
  ICD_ELOST = -1,    // the session is latched (now or before): icd_state says why. Nothing was sent by this call
  ICD_EINVAL = -2,   // an argument or bound refused here, nothing sent. On an ACCESS (config, window, fence, token)
                     // it is a driver bug and also latches ICD_ST_MISUSE; on setup (open, bar_open, dma_alloc) it does not
  ICD_EFORK = -3,    // this process is a forked child of the session's opener: nothing touched, nothing latched
  ICD_EFULL = -4,    // a fixed limit (DMA buffers per session, split reads in flight): nothing sent, nothing latched
  ICD_EBUSY = -5,    // a signal handler re-entered the transport on the thread inside it (other threads wait for the
                     // session lock instead): nothing sent by this call; latches ICD_ST_MISUSE, a dropped write must
                     // not go unseen
};
// icd_quiesce's result
enum { ICD_BM_OFF = 0,       // PCI_COMMAND read back with bus mastering clear
       ICD_BM_UNKNOWN = 2 }; // anything else: lost, refused, all ones (no function there), or still set

// ---- the sticky state ----
enum {
  ICD_ST_OK = 0,
  ICD_ST_LOST = 1,     // the transport: a deadline, a broken or out-of-contract stream, the peer gone
  ICD_ST_MISUSE = 2,   // a driver bug caught here: outside a window, misaligned, concurrent use, a bad token
  ICD_ST_FOREIGN = 3,  // this process is a forked child of the opener (computed, not latched)
  ICD_ST_CRASHED = 4,  // the crash handler ran in this process (computed from the process-wide flag)
};

// ---- capabilities ----
#define ICD_CAP_LIVE 0x1             // a real device: a reset and a firmware unload mean something (macuda's `live`)
#define ICD_CAP_MAPPED 0x2           // some windows are mapped pointers: icd_wmb issues a hardware barrier
#define ICD_CAP_OWNER_CLEARS_BM 0x4  // something outside this process clears bus mastering when the session ends
                                     // (an own dext that does it in Stop; set by no backend yet, see transport.md)
#define ICD_CAP_NO_DEVICE 0x8        // no bus at all (null, replay): quiesce has nothing to clear
#define ICD_CAP_REPLAY_CLOCK 0x10    // the session's wall clock is not the card's (a replay): a diagnostic the driver
                                     // makes only because time passed (gsp.c rpc_wait's 5 s report) is not made

typedef struct icd_dev icd_dev_t;
typedef struct icd_bar icd_bar_t;
typedef struct icd_dma icd_dma_t;

// A split read's token (audit L1: macuda kept one pending slot per connection and an async value inside each window,
// which windows copied by value carried along). The value lives in the CALLER's token; several may be in flight, on
// any windows. Taken once.
typedef struct { uint64_t seq; uint64_t val; uint32_t len; int state; } icd_tok_t;

// ---- a window onto a BAR, or onto host DMA memory ----
#define ICD_WIN_DEVICE 0x1   // device memory: every access starts 4-byte aligned in the BAR. server.c's mmio_copy and
                             // a mapped store both access it as 32-bit words (an unaligned word access to device
                             // memory faults the server, which ends the session with bus mastering on); a tail shorter
                             // than a word goes byte-wide, as server.c does
#define ICD_WIN_HOST 0x2     // host memory (a DMA view): any size and alignment

struct icd_bar_ops {   // offsets are window-relative and already bounds-checked; the backend adds the window's base
  int (*rd)(const icd_bar_t *b, uint64_t off, void *dst, size_t n);         // a round trip: after every prior write
  int (*wr)(const icd_bar_t *b, uint64_t off, const void *src, size_t n);   // posted, ordered
  int (*rd_issue)(const icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *t);   // NULL: answered at issue by rd
  int (*rd_take)(const icd_bar_t *b, icd_tok_t *t, void *dst, uint32_t len);
};
// Copy it freely: it holds no mutable state. icd_bar_sub makes a checked sub-window (macuda's mmu.c:242-244 copied a
// window and moved its offset by hand).
struct icd_bar {
  volatile uint8_t *ptr;   // non-NULL: mapped, the window's first byte; NULL: every access is a call through ops
  uint64_t base;           // the window's offset inside its BAR or resource (what the backend adds)
  uint64_t size;           // its length: every access is checked against it
  int index;               // BAR index; a replay resource id; -1 for host memory
  unsigned flags;          // ICD_WIN_*
  icd_dev_t *dev;          // NULL: a closed or never-opened window (every access is refused)
  const struct icd_bar_ops *ops;
};

// ---- host memory the device can read (DMA) ----
struct icd_dma {
  void *va;
  size_t size;
  uint64_t *pages;   // the device's 4 KB page addresses (IOVAs)
  size_t npages;
  icd_bar_t view;    // how the driver touches these bytes: the mapping itself, or the replay's checked view
  void *ctx;
};

// ---- the device ----
struct icd_dev_ops {   // the backend's half; callers use the icd_* wrappers below, which gate and check first
  int (*cfg_rd)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
  int (*cfg_wr)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v);
  int (*bar_info)(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size);
  int (*bar_open)(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out);   // already range-checked
  int (*dma_alloc)(icd_dev_t *d, size_t size, icd_dma_t *out);
  void (*dma_free)(icd_dev_t *d, icd_dma_t *dma);
  int (*fence)(icd_dev_t *d);      // every posted write has landed
  int (*quiesce)(icd_dev_t *d);    // ICD_BM_OFF or ICD_BM_UNKNOWN
  int (*reset)(icd_dev_t *d);      // function level reset
  void (*close)(icd_dev_t *d);     // releases everything; in a foreign process, memory only
  // Not a recovery op: the backend's half of "mark lost and disconnect" (design.zh-TW.md, decided 2), run once by
  // the latch BEFORE anything is logged, so the owner outside (icudad) sees the session end at once. NULL: nothing.
  void (*on_lost)(icd_dev_t *d);
  // A config read the driver makes on a wall-clock cadence (icd_cfg_rd_timed). NULL: it is an ordinary cfg_rd, which
  // is what every backend that talks to a device wants; only the replay answers it differently.
  int (*cfg_rd_timed)(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
};
// Public so the inline accessors can gate; every field is the library's (read-only to callers).
struct icd_dev {
  const struct icd_dev_ops *ops;
  void *ctx;
  const char *name;            // "tinygpu", "null", "replay"
  unsigned caps;               // ICD_CAP_*
  uint32_t timeout_ms;         // a round trip's deadline
  unsigned gen;                // icd_proc_gen when opened
  pid_t owner;                 // the opener's pid
  _Atomic int state;           // ICD_ST_LOST / ICD_ST_MISUSE once latched; 0 before
  _Atomic int claimed;         // the latch's writer
  char why[256];               // the first cause (complete once state is nonzero)
  unsigned long serial;        // this session's number: icd_session_serial as its open left it (never 0)
};

extern _Atomic unsigned icd_proc_gen;   // bumped in every forked child (pthread_atfork), before it returns from fork
// bumped by every session's open (icd_dev_init), which takes the new value as its icd_dev_t.serial: unique per open, so
// a session at a closed one's address is a different session (module D's error slot, libicuda/src/drv/err.c)
extern _Atomic unsigned long icd_session_serial;
// The serial of the one session this process opened and has not closed, when there is exactly one; 0 otherwise (none,
// or several). A forked child starts with none: the sessions it inherited are the opener's. The driver's error slot
// appends a session's cause to a message that does not name its session only when this says the message can be about
// no other (module D, libicuda/src/drv/err.c).
unsigned long icd_sole_session(void);
extern _Atomic int icd_crashed;         // set by the crash handler (crash_handler.c), never cleared

// the gate every op passes first: ICD_OK, or why nothing may be done
static inline int icd_gate(icd_dev_t *d) {
  if (!d) return ICD_EINVAL;
  if (atomic_load_explicit(&icd_crashed, memory_order_relaxed)) return ICD_ELOST;
  if (atomic_load_explicit(&icd_proc_gen, memory_order_relaxed) != d->gen) return ICD_EFORK;
  if (atomic_load_explicit(&d->state, memory_order_acquire)) return ICD_ELOST;
  return ICD_OK;
}

// ---- opening ----
// The TinyGPU socket protocol (common/tg.h), through common/tg_conn's engine. path NULL: TINYNV_SOCKET (macuda's
// variable; empty means none). Always guarded: the real server's ${TMPDIR}tinygpu.sock is refused (tg_is_real_socket),
// because the card's owner is icudad and libicuda talks to it, never to the server directly.
int icd_open_tinygpu(const char *path, icd_dev_t **out);
// Adopt a duplicate of an already connected, unnamed Unix socketpair endpoint. This is for an owner-created
// private client channel; named peers (including the real TinyGPU server socket) are refused. The caller keeps fd.
int icd_open_tinygpu_socketpair(int fd, icd_dev_t **out);
// The null device, for offline tests: a fake config space (an NVIDIA id, memory decode on, bus mastering off), BAR0
// 16 MB and BAR1 32 MB of host memory, DMA from anonymous memory with fake page addresses. Windows are mapped
// pointers, or calls through ops with ICD_NULL_RPC (so both paths run offline).
#define ICD_NULL_RPC 0x1
int icd_open_null(unsigned flags, icd_dev_t **out);
// replay: the driver against a recorded boot (<prefix>.trace and <prefix>.blob), see icuda_replay.h
int icd_open_replay(const char *prefix, icd_dev_t **out);
void icd_close(icd_dev_t *d);
void icd_set_timeout(icd_dev_t *d, uint32_t ms);
// The message of this thread's last failure (setup failures and latches), "" when none.
const char *icd_last_error(void);

// ---- the state ----
// ICD_ST_*, and when why is non-NULL its first cause. A forked child sees ICD_ST_FOREIGN; after the crash handler,
// ICD_ST_CRASHED.
int icd_state(icd_dev_t *d, char *why, size_t n);

// ---- device ops (gated, checked, then the backend) ----
// config: off < 4096, size 1, 2 or 4, naturally aligned, and for a write a value that fits the size (audit L8)
int icd_cfg_rd(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);   // *v all ones on failure
// The same read, declared as one made on a wall-clock cadence (the start-up wait's PCI_COMMAND check, gsp.c rpc_wait):
// how many of them a run makes, and where they fall among its other ops, depends on time, not on the device. On a device
// it is exactly icd_cfg_rd. A replay of a live recording answers one that the recording has no read for at that point
// with the value the driver already read there, without moving its cursor (pci_replay.c u_cfg_rd_timed).
int icd_cfg_rd_timed(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t *v);
int icd_cfg_wr(icd_dev_t *d, uint32_t off, uint32_t size, uint32_t v);
int icd_bar_info(icd_dev_t *d, int bar, uint64_t *base, uint64_t *size);
// A window [off, off + size) of a BAR; size 0 means to the BAR's end. Refused (ICD_EINVAL, not latched) when it does
// not fit the BAR or wraps (audit M4: macuda's `bar_size - off` underflowed and the bound check passed on the wrap).
int icd_bar_open(icd_dev_t *d, int bar, uint64_t off, uint64_t size, icd_bar_t *out);
// A sub-window of a window, checked the same way (device windows keep 4-byte alignment)
int icd_bar_sub(const icd_bar_t *b, uint64_t off, uint64_t size, icd_bar_t *out);
static inline void icd_bar_close(icd_bar_t *b) { memset(b, 0, sizeof(*b)); }
int icd_dma_alloc(icd_dev_t *d, size_t size, icd_dma_t *out);
void icd_dma_free(icd_dev_t *d, icd_dma_t *dma);
int icd_fence(icd_dev_t *d);     // every posted write has landed (a round trip over a socket)
int icd_quiesce(icd_dev_t *d);   // bus mastering off and read back: ICD_BM_OFF, or ICD_BM_UNKNOWN. Never from a handler
int icd_reset(icd_dev_t *d);
// Host-memory stores before the next window store (audit M8): a compiler barrier always, and on a device with mapped
// windows `dmb oshst` (arm64; what Linux's writel issues before its store) or `sfence` (x86). RPC orders by the syscall.
static inline void icd_wmb(icd_dev_t *d) {
  __asm__ __volatile__("" ::: "memory");
  if (d && (d->caps & ICD_CAP_MAPPED)) {
#if defined(__aarch64__)
    __asm__ __volatile__("dmb oshst" ::: "memory");
#elif defined(__x86_64__)
    __asm__ __volatile__("sfence" ::: "memory");
#else
    atomic_thread_fence(memory_order_seq_cst);
#endif
  }
}

// ---- window access ----
// A refused access latches ICD_ST_MISUSE and returns ICD_EINVAL (out of line: it formats the cause).
int icd_misuse(icd_bar_t *b, const char *what, uint64_t off, uint64_t n);
static inline int icd_win_fits(const icd_bar_t *b, uint64_t off, uint64_t n) { return off <= b->size && n <= b->size - off; }
// device windows: the access starts on a word in the BAR (the window's base is kept aligned by bar_open and bar_sub)
static inline int icd_win_aligned(const icd_bar_t *b, uint64_t off) { return !(b->flags & ICD_WIN_DEVICE) || !(off & 3); }
static inline int icd_win_check(icd_bar_t *b, const char *what, uint64_t off, uint64_t n) {
  int g = icd_gate(b->dev);
  if (g) return g;
  if (!icd_win_fits(b, off, n) || !icd_win_aligned(b, off)) return icd_misuse(b, what, off, n);
  return ICD_OK;
}
// mapped device memory, as server.c's mmio_copy does it: whole words, then a byte-wide tail; the host side through
// memcpy, so no unaligned uint32_t access to host memory (audit L12)
static inline void icd_mapped_rd(const icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  if (!(b->flags & ICD_WIN_DEVICE)) { memcpy(dst, (const void *)(b->ptr + off), n); return; }
  size_t i = 0;
  for (; i + 4 <= n; i += 4) { uint32_t w = *(volatile const uint32_t *)(const volatile void *)(b->ptr + off + i); memcpy((uint8_t *)dst + i, &w, 4); }
  for (; i < n; i++) ((uint8_t *)dst)[i] = b->ptr[off + i];
}
static inline void icd_mapped_wr(const icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  if (!(b->flags & ICD_WIN_DEVICE)) { memcpy((void *)(b->ptr + off), src, n); return; }
  size_t i = 0;
  for (; i + 4 <= n; i += 4) { uint32_t w; memcpy(&w, (const uint8_t *)src + i, 4); *(volatile uint32_t *)(volatile void *)(b->ptr + off + i) = w; }
  for (; i < n; i++) b->ptr[off + i] = ((const uint8_t *)src)[i];
}
static inline int icd_rd(icd_bar_t *b, uint64_t off, void *dst, size_t n) {
  int rc = icd_win_check(b, "read", off, n);
  if (rc == ICD_OK && b->ptr) { icd_mapped_rd(b, off, dst, n); return ICD_OK; }
  if (rc == ICD_OK) rc = b->ops->rd(b, off, dst, n);
  if (rc != ICD_OK) memset(dst, 0xff, n);   // a failed read reads all ones, as before, and the latch says why
  return rc;
}
static inline int icd_wr(icd_bar_t *b, uint64_t off, const void *src, size_t n) {
  int rc = icd_win_check(b, "write", off, n);
  if (rc == ICD_OK && b->ptr) { icd_mapped_wr(b, off, src, n); return ICD_OK; }
  return rc == ICD_OK ? b->ops->wr(b, off, src, n) : rc;
}
static inline int icd_rd32(icd_bar_t *b, uint64_t off, uint32_t *v) { return icd_rd(b, off, v, 4); }
static inline int icd_wr32(icd_bar_t *b, uint64_t off, uint32_t v) { return icd_wr(b, off, &v, 4); }
// the split read: 1 to 8 bytes (device windows: 4 or 8). Its value is as of the issue: writes posted after it run
// after it. Take it once, on the same window.
int icd_rd_issue(icd_bar_t *b, uint64_t off, uint32_t len, icd_tok_t *t);
int icd_rd_take(icd_bar_t *b, icd_tok_t *t, void *dst, uint32_t len);

// ---- the end of the process (audit C1, H3, H5, M2, M6) ----
// Run fn(arg) once from atexit, in the opener only: in a forked child, after the crash handler, or when d is latched
// by a fork mismatch, it is skipped. SIGPIPE is blocked for it (audit M2). One registration per process.
int icd_atexit_teardown(icd_dev_t *d, void (*fn)(void *), void *arg);
// The crash path: for each of SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGTRAP, SIGINT, SIGTERM, SIGHUP and SIGQUIT
// whose disposition is SIG_DFL (an inherited SIG_IGN and a host's handler are left alone, audit M6), a handler that
// marks the process crashed, writes one preformatted line to fd 2 only if fd 2 can take it at once (no waiting), and
// _exits with 128 + the signal. The mark is TinyGPU's stop flag (tg_conn_set_stop): a write running on another thread
// starts no new send(2), so no new message header reaches the session (the current send(2) may carry the rest of the
// message being sent; see docs/transport.md). It never touches a session: the owner outside (icudad) sees the session end and clears bus mastering.
// All signals are blocked while it runs; it runs on an alternate stack on the installing thread. libicuda/src/
// crash_handler.c holds the handler alone, and test/handler_reach.sh checks every function it can reach.
// Returns ICD_OK when every one of these signals is covered after the call: it carries this handler, or it was left to
// the host (SIG_IGN or a handler of its own). ICD_EINVAL, naming the signals, when a SIG_DFL one could not be given the
// handler or a disposition could not be read: the caller must not open a card then (tinynv.c device_boot refuses).
int icd_crash_install(void);
void icd_crash_uninstall(void);   // restores what was there (tests)

// ---- test hooks ----
void icd_null_counts(icd_dev_t *d, unsigned long *resets, unsigned long *fences);   // what the null device saw
#endif
