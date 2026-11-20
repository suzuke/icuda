// Module D: the shared state of the exec layer, private to libicuda/src/exec/*.c (exec.h keeps the public API).
// exec.c was split along the state each part owns (docs/audit/D-execution.md, "Splitting exec.c"); this header holds
// what more than one of the parts uses. The split moved code and nothing else: functions that had been static and are
// now called from another part carry an exi_ prefix, so no short name (run, arena, now) reaches the link namespace.
#ifndef TINYNV_EXEC_INTERNAL_H
#define TINYNV_EXEC_INTERNAL_H
// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c.
// Audit: docs/audit/D-execution.md (exec.c: rewrite the error and lifetime paths, and split; H3 H5-H9 M3 M4 M6 L8 L11 L12 L14 L15 L18).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// See exec.h. This is the thinnest layer that turns encoded bytes into work a GPU actually does.
//
// It was deliberately synchronous - every batch submitted and then waited on - because the first question about a driver
// that has never run a kernel is whether the kernel ran, not how fast. That question is answered: an 8B model runs and
// produces correct text. The answer cost 600 waits per decoded token, each one a round trip to the card for work that
// nothing was waiting on, and that was most of the decode time.
//
// So work is submitted without the caller waiting, and that is now the default. It was not always: the first async
// submission took the card off the bus on Session A's exotic-kernel op set, and a driver that drops a card is worse
// than a slow one, so it spent a day being asked for by name while the three bugs behind that drop were found - a copy
// engine releasing a semaphore the engine had not reached (9db55a5), one semaphore slot written by two engines
// (de14f96), and whole chains overlapping because nothing ordered one against the next (588ba25). What flipped this
// default is not the speed, it is that the async path has since carried both target models through op-verify, a
// five-hundred token decode, byte-identical greedy runs and every hardware session, while the synchronous path was
// only ever the one that answered the first question. Synchronous remains, whole and tested, as TINYNV_SYNC=1: a
// driver whose fast path is new should keep its slow one reachable in one word. Three things make async safe, and all
// three are load-bearing:
//
//   The scratch an engine reads from is not reused until it has finished with it. The arena is only reset when it runs
//   out of room, and resetting waits for everything outstanding first - so a wrap costs one wait per few thousand
//   batches instead of one per batch.
//
//   Work on one queue is ordered against work on the other by a semaphore acquire in the command stream, not by the
//   host. Compute and copy run independently, so a copy submitted after a kernel could otherwise read what the kernel
//   had not yet written. The recorded oracle orders its queues exactly this way.
//
//   Anything that reads a result, or takes away memory the engine might still be reading, waits first. There are few
//   such places and they are named at each call.
#include "exec.h"
#include "tinynv_internal.h"
#include "nv_structs.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SEM_BYTES   0x1000
// Where each queue's slot lives in that allocation. Far enough apart that two engines writing at once are not writing
// the same cache line, which is not required for correctness here but costs nothing to avoid.
#define SEM_SLOT(i) ((uint64_t)(i) * 128)
// Two scratch slots for the engine's own clock, used only under the profile. A timestamped release writes the payload
// and then the clock eight bytes after it, so each needs sixteen bytes; they sit well clear of the queue slots.
//
// They exist because the residual this driver has left against the vendor is invisible to host-side profiling. The host
// spends about a microsecond a launch and the wall clock allows four and a half, so three quarters of a launch is the
// engine either working or waiting, and only the engine can say which. TS_DONE is written when a batch finishes;
// TS_START at the head of the first batch after the host stood still. The difference is the card idle across a
// synchronisation - the refill - which is the one bucket large enough to hold what is missing.
#define SEM_TS_START 384
// A second head stamp, taken BEFORE the batch's cross-queue acquire. The pair brackets the acquire exactly: one clock
// when the engine reaches this batch, one when it is allowed to proceed. See batch_begin.
#define SEM_TS_PRE   512
// When the copy engine last finished something. Read at the moment the host's wait returns, which is before the next
// batch's descriptor delivery, so what it holds then is the copy the token ENDED with - the logits coming back.
#define SEM_TS_COPY  640
// When the compute engine went idle at the end of a chained batch, written by a host release that waits for idle, into
// an address nothing else touches. Not read from the timeline's own report: see tinynv_exec_flush.
#define SEM_TS_TAIL  768
// Profile-only stamps for a resident token's chains: sixteen bytes each from 1024, one per chain (64 at most).
#define SEM_TS_CHAIN(k) (1024 + 16 * (uint64_t)(k))
// When the copy engine BEGAN a transfer, as against when it finished. Stamped as the batch's first method after its
// acquire, so the pair brackets the transfer itself and separates "late to start" from "slow to run".
#define SEM_TS_CSTART 896
// TINYNV_CE_ROUTE: the dedicated copy channel's own timeline slot, between the copy queue's (128) and the first profile
// stamp (384). Written only by that channel - its class-binding batch, then its copy engine's releases - with values of
// its own counter (ex->ce_reserved), never the shared one: two engines releasing one counter out of order would let a
// wait for a later value be satisfied by an earlier one.
#define SEM_CE 256
// Its command buffers, in host memory as test_hw_ce_overlap's were: one slot per batch, recycled once the CE value that
// last used the slot has been reached. A routed batch is two acquires, one transfer and a release - about 30 dwords.
#define CE_CMD_SLOT_BYTES 512u
// and after the slots, the init self-check's 4 KB source and 4 KB destination
#define CE_CHECK_OFF ((uint64_t)TINYNV_CE_CMD_SLOTS * CE_CMD_SLOT_BYTES)
#define CE_CHECK_BYTES 4096u
#define CE_CMD_BYTES (CE_CHECK_OFF + 2ull * CE_CHECK_BYTES)
// Command buffers and descriptors both. Large on purpose: the arena wrapping is the only thing that stalls now, so
// its size is how many batches run between stalls - a few thousand here, against roughly six hundred launches a token.
#define CMD_BYTES   0x400000
// What the command buffer region gets of it; the rest is descriptors and their constant buffers.
#define CMD_REGION_BYTES 0x80000
// Megabytes of descriptor region when the copy engine delivers it and the window no longer bounds its size.
#define DESC_MB_DEFAULT 64
#define STAGE_BYTES (16u << 20)  // host memory copies pass through, a chunk at a time

// Phases, named so a reader of the summary does not have to hold an order in their head.
// WAIT and BLOCKED were added because the profile could not answer the question it was built for.
//
// On the 35B mixture the host spends 1.05 us a launch against a wall-clock budget of 4.6, so it is idle three quarters
// of the time - which means submission cost cannot be what separates us from the vendor driver on that model, and every
// lever aimed at submission would have missed. The time is somewhere the profile did not look, and the only bucket big
// enough is the host standing still at a synchronisation: llama.cpp asks for one about nineteen times a token.
//
// WAIT is every call; BLOCKED is only the ones that actually had to wait for the engine. The difference matters,
// because a wait that was already satisfied costs nothing and a wait that was not is the GPU and the host taking turns
// instead of overlapping.
enum { PROF_LAUNCH, PROF_FLUSH, PROF_PUSH, PROF_SUBMIT, PROF_POLL, PROF_RING, PROF_WAIT, PROF_BLOCKED, PROF_N };
#define PROF_START(ex) double prof_t0_ = (ex)->profile ? exi_now() : 0.0
#define PROF_END(ex, which) do { if ((ex)->profile) { (ex)->prof_ns[which] += (uint64_t)((exi_now() - prof_t0_) * 1e9); \
                                                      (ex)->prof_n[which]++; } } while (0)

// Which region an allocation comes from. Descriptors and their constant buffers in one, command buffers in the other,
// exactly one writer each - which is what turns the wrap guard below from a partial check into a sufficient one.
enum { AR_DESC, AR_CMD };

// A wait that has gone on this long asks whether the gpu is still there (tinynv_gpu_probe), and then again this often.
#define PROBE_AFTER_S 0.25
#define PROBE_EVERY_S 0.25

// ---- defined in one part, used in another ----
// (exi_run is the one exec.c declared ahead of its definition: batch_begin pushes held inline uploads out through it.)
double exi_now(void);   // timeline.c
uint64_t exi_sem_read_slot(tinynv_exec_t *ex, int q);   // timeline.c
int exi_sem_reached(tinynv_exec_t *ex, uint64_t value);   // timeline.c
int exi_ce_wait(tinynv_exec_t *ex, uint64_t value, double seconds);   // timeline.c
tinynv_exec_order_t *exi_dep(tinynv_exec_t *ex, tinynv_exec_order_t *o);   // timeline.c
tinynv_exec_order_t *exi_caller(tinynv_exec_t *ex);   // timeline.c
uint64_t exi_caller_need_ce(tinynv_exec_t *ex);   // timeline.c
void exi_caller_want_q(tinynv_exec_t *ex, uint64_t want[2]);   // timeline.c
void exi_note_q(tinynv_exec_order_t *o, int q, uint64_t v);   // timeline.c
int exi_arena_fits(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align);   // batch.c
void *exi_arena(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align, uint64_t *va);   // batch.c
int exi_batch_begin(tinynv_exec_t *ex, tinynv_queue_t *q, uint32_t dwords, tinynv_cmdbuf_t *c, uint64_t *va);   // batch.c
int exi_submit_batch(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va, uint64_t upto, int links);   // batch.c
int exi_run(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va);   // batch.c
void exi_inline_pend_push(tinynv_exec_t *ex, uint64_t dst, const void *src, uint32_t len);   // flush.c
extern const char *const exi_prof_name[8];   // diag.c
int32_t exi_kprof_row(tinynv_exec_t *ex, const tinynv_kernel_desc_t *k);   // diag.c
void exi_kprof_harvest(tinynv_exec_t *ex, uint64_t reached, int window_end);   // diag.c
void exi_kprof_report(tinynv_exec_t *ex);   // diag.c
uint64_t exi_qmd_sum(const uint8_t *b);   // diag.c
void exi_postmortem_desc(tinynv_exec_t *ex, uint64_t head_off);   // diag.c
// D-H5: the poisoned state (timeline.c). exi_poison records the first cause and returns -1; exi_refuse is every entry
// point's first line: it poisons on a batch left open by an earlier call, and refuses while poisoned.
int exi_poison(tinynv_exec_t *ex, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int exi_flush_held(tinynv_exec_t *ex);      // the chain and every held upload handed over (flush.c)
int exi_ring(tinynv_exec_t *ex);            // tinynv_submit_ring, poisoning on failure (timeline.c)
int exi_submit(tinynv_exec_t *ex, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords);   // tinynv_submit, likewise
int exi_ring_complete(tinynv_exec_t *ex);   // tinynv_submit_ring_complete, likewise
int exi_refuse(tinynv_exec_t *ex);
#endif
