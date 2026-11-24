


#ifndef TINYNV_EXEC_INTERNAL_H
#define TINYNV_EXEC_INTERNAL_H
// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.c.


#include "exec.h"
#include "tinynv_internal.h"
#include "nv_structs.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SEM_BYTES   0x1000


#define SEM_SLOT(i) ((uint64_t)(i) * 128)


#define SEM_TS_START 384


#define SEM_TS_PRE   512


#define SEM_TS_COPY  640


#define SEM_TS_TAIL  768

#define SEM_TS_CHAIN(k) (1024 + 16 * (uint64_t)(k))


#define SEM_TS_CSTART 896


#define SEM_CE 256


#define CE_CMD_SLOT_BYTES 512u

#define CE_CHECK_OFF ((uint64_t)TINYNV_CE_CMD_SLOTS * CE_CMD_SLOT_BYTES)
#define CE_CHECK_BYTES 4096u
#define CE_CMD_BYTES (CE_CHECK_OFF + 2ull * CE_CHECK_BYTES)


#define CMD_BYTES   0x400000

#define CMD_REGION_BYTES 0x80000

#define DESC_MB_DEFAULT 64
#define STAGE_BYTES (16u << 20)


enum { PROF_LAUNCH, PROF_FLUSH, PROF_PUSH, PROF_SUBMIT, PROF_POLL, PROF_RING, PROF_WAIT, PROF_BLOCKED, PROF_N };
#define PROF_START(ex) double prof_t0_ = (ex)->profile ? exi_now() : 0.0
#define PROF_END(ex, which) do { if ((ex)->profile) { (ex)->prof_ns[which] += (uint64_t)((exi_now() - prof_t0_) * 1e9); \
                                                      (ex)->prof_n[which]++; } } while (0)


enum { AR_DESC, AR_CMD };


#define PROBE_AFTER_S 0.25
#define PROBE_EVERY_S 0.25


double exi_now(void);
uint64_t exi_sem_read_slot(tinynv_exec_t *ex, int q);
int exi_sem_reached(tinynv_exec_t *ex, uint64_t value);
int exi_ce_wait(tinynv_exec_t *ex, uint64_t value, double seconds);
tinynv_exec_order_t *exi_dep(tinynv_exec_t *ex, tinynv_exec_order_t *o);
tinynv_exec_order_t *exi_caller(tinynv_exec_t *ex);
uint64_t exi_caller_need_ce(tinynv_exec_t *ex);
void exi_caller_want_q(tinynv_exec_t *ex, uint64_t want[2]);
void exi_note_q(tinynv_exec_order_t *o, int q, uint64_t v);
int exi_arena_fits(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align);
void *exi_arena(tinynv_exec_t *ex, int r, uint64_t bytes, uint64_t align, uint64_t *va);
int exi_batch_begin(tinynv_exec_t *ex, tinynv_queue_t *q, uint32_t dwords, tinynv_cmdbuf_t *c, uint64_t *va);
int exi_submit_batch(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va, uint64_t upto, int links);
int exi_run(tinynv_exec_t *ex, tinynv_queue_t *q, tinynv_cmdbuf_t *c, uint64_t cmdbuf_va);
void exi_inline_pend_push(tinynv_exec_t *ex, uint64_t dst, const void *src, uint32_t len);
extern const char *const exi_prof_name[8];
int32_t exi_kprof_row(tinynv_exec_t *ex, const tinynv_kernel_desc_t *k);
void exi_kprof_harvest(tinynv_exec_t *ex, uint64_t reached, int window_end);
void exi_kprof_report(tinynv_exec_t *ex);
uint64_t exi_qmd_sum(const uint8_t *b);
void exi_postmortem_desc(tinynv_exec_t *ex, uint64_t head_off);


int exi_poison(tinynv_exec_t *ex, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int exi_flush_held(tinynv_exec_t *ex);
int exi_ring(tinynv_exec_t *ex);
int exi_submit(tinynv_exec_t *ex, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords);
int exi_ring_complete(tinynv_exec_t *ex);
int exi_refuse(tinynv_exec_t *ex);
#endif
