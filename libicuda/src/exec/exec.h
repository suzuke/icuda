// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/exec.h.


#ifndef TINYNV_EXEC_H
#define TINYNV_EXEC_H
#include "cubin.h"
#include "gpu.h"
#include "qmd.h"
#include "submit.h"


#ifndef TINYNV_EXEC_SEGMENTS
#define TINYNV_EXEC_SEGMENTS 8
#endif


#define TINYNV_EXEC_REBASE_AT 0xF0000000ull


#define TINYNV_EXEC_CHAIN_MAX 1024


#define TINYNV_DELTA_SPANS_MAX       4096
#define TINYNV_DELTA_LAUNCH_RUNS_MAX 64


typedef struct { uint64_t q[2], ce; uint32_t epoch; } tinynv_exec_order_t;

typedef struct { uint32_t lo, hi; } tinynv_delta_span_t;


#define TINYNV_KPROF_SLOTS 16384
#define TINYNV_KPROF_ROWS 1024
#define TINYNV_KPROF_INDEX (TINYNV_KPROF_ROWS * 4)
typedef struct {
  uint64_t at;
  int32_t row;
  uint8_t first;
  uint8_t boundary;
  uint8_t tail;
  uint8_t broken;
} tinynv_kprof_slot_t;


#define TINYNV_GRAPH_CHAINS 128
typedef struct { uint64_t head_va, tail_va; uint8_t *head_host; tinynv_qmd_t tail_qmd; uint32_t n; } tinynv_graph_chain_t;
typedef struct tinynv_graph_rec {
  tinynv_vmap_t mem;
  tinynv_vmap_t mirror;
  uint64_t size, used;
  uint8_t *prev_host;
  tinynv_qmd_t prev_qmd;
  tinynv_graph_chain_t chains[TINYNV_GRAPH_CHAINS];
  int nchains;
  uint32_t n;
  int sealed, failed;
  uint64_t launches;
  int handed;
} tinynv_graph_rec_t;
typedef struct {
  const void *key;
  char name[112];
  uint64_t n, ns, max_ns;
} tinynv_kprof_row_t;


_Static_assert(TINYNV_DELTA_SPANS_MAX >= TINYNV_EXEC_CHAIN_MAX, "every launch in a chain needs a delta slot");


typedef struct {
  tinynv_vmap_t mem;
  uint8_t *shadow;


  uint8_t *last_delivered;
  uint64_t size, next, dirty_lo, dirty_hi;


  uint64_t used_lo, used_hi;


  uint64_t seg_value[TINYNV_EXEC_SEGMENTS];


  uint64_t seg_entered;
} tinynv_exec_region_t;


uint64_t tinynv_arena_place(const tinynv_exec_region_t *rg, uint64_t bytes, uint64_t align, int *wrap);
uint64_t tinynv_arena_wait_for(const tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes);
uint64_t tinynv_arena_enter(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes);
void tinynv_arena_take(tinynv_exec_region_t *rg, uint64_t off, uint64_t bytes);
void tinynv_arena_mark(tinynv_exec_region_t *rg, uint64_t lo, uint64_t hi, uint64_t value);
void tinynv_arena_submitted(tinynv_exec_region_t *rg, uint64_t value);
int tinynv_arena_rewind(tinynv_exec_region_t *rg);


#define TINYNV_EXEC_CHAIN_DEFAULT 128

#define TINYNV_SHARED_WINDOW 0x729400000000ull
#define TINYNV_LOCAL_WINDOW  0x729300000000ull

typedef struct {
  tinynv_gpu_t *g;


  tinynv_vmap_t sem;
  uint64_t q_last[2];
  uint64_t sem_high[2];
  uint64_t nbackwards;

  tinynv_exec_region_t region[2];


  int arena_vram;


  int defer_ring;
  tinynv_vmap_t cmd;


  tinynv_vmap_t stage[2];


  uint64_t stage_pend[2];
  int stage_single;


  uint64_t claim_up_n, claim_up_blocked, claim_ext_n, claim_ext_blocked;
  tinynv_vmap_t slm;
  uint64_t timeline;


  struct {
    tinynv_qmd_t qmd;
    uint8_t *host;
    uint64_t va;


    uint32_t len;
    uint32_t kslot;
  } chain[TINYNV_EXEC_CHAIN_MAX];
  int nchain;
  int chain_max;
  int chain_prefetch;


  uint64_t reserved;


  uint64_t flush_lo;
  int flush_n;


#define TINYNV_EXEC_TRAIL 128
  struct {
    uint64_t va;
    uint64_t acquire;
    uint64_t acquire_other;
    uint64_t upto;
    uint64_t seq;
    uint64_t slot;
    uint64_t head_va;
    uint64_t head_sum;
    uint32_t dwords;
    uint8_t copy;
    uint8_t links;
  } trail[TINYNV_EXEC_TRAIL];


  int ntrail;
  uint64_t ndropped;
  uint64_t nsubmit;


  uint64_t pending_acquire, pending_acquire_other;
  uint64_t pending_head_va, pending_head_sum;
  tinynv_queue_t *last_q;
  int ready;


  int sync;


  int tail_release;


  uint32_t inline_max;


  int qmd_membar, qmd_invalidate;
  int download_sync_first;
  int inline_upload;


  uint64_t inline_n, inline_bytes, upload_ce_n, inline_batches_saved, inline_forced_n, inline_rode_flush_n;


  uint64_t up_calls, up_chunks, up_busy_n, up_idle_n, up_hist[8], up_load_chunks;
  double up_memcpy_s, up_submit_s, up_wait_s;


#define TINYNV_INLINE_PEND_CAP_N     128
#define TINYNV_INLINE_PEND_CAP_BYTES 65536
  struct { uint64_t dst; uint32_t off, len; } inline_pend[TINYNV_INLINE_PEND_CAP_N];
  unsigned inline_pend_n, inline_pend_max;
  uint32_t inline_pend_bytes, inline_pend_bytes_max;
  uint8_t inline_pend_buf[TINYNV_INLINE_PEND_CAP_BYTES];


  int needs_wait, submitting_inline;


  int after_stall;


  int in_chain_flush;


  int poisoned;
  char poison_why[256];
  int batch_open;


  void (*unlock)(void *), (*relock)(void *);
  void *lock_arg;
  int yield_next, waiters, closing;
  int hybrid_delivery;
  int delta_delivery;
  uint32_t delta_gap;
  uint32_t delta_aggregate_max;

  tinynv_delta_span_t delta_span[TINYNV_DELTA_SPANS_MAX];
  unsigned short_chain;
  uint64_t hybrid_n;
  uint64_t delta_n, delta_bytes, delta_skip_n, delta_full_n;


  uint64_t delta_span_n, delta_pb_bytes, delta_collapse_n;


  int delta_rewind;
  uint64_t delta_rewind_n;

  struct { uint64_t seq, lo, hi, upto, wraps; uint32_t n, ns, path, flags; } frec[64];
  uint64_t frec_n;


  int no_chain_deps;


  uint64_t wraps[2], wrap_wait_ns, seg_waits;
  uint64_t nsubmit_kind[3];

  struct { uint32_t dwords; uint8_t copy, links; } hist[128];
  uint32_t nhist;


  int arena_dma;
  tinynv_vmap_t mirror;
  int profile;
  uint64_t prof_ns[8], prof_n[8];


  int kprof;
  int kprof_on;
  int kprof_skip;
  tinynv_vmap_t kring;
  tinynv_kprof_slot_t *kslot;
  uint32_t kwrite, kharvest;
  uint64_t kprev_clock;
  int kprev_valid, kgap_break;
  int kboundary_pending;
  uint64_t kwindows;
  uint64_t kstamped, kmissing, klost, kskipped, kbackwards;
  uint64_t kboundary_ns, kboundary_n, kfirst_n, kfirst_ns, kattr_ns, kattr_n, kunnamed_ns, kunnamed_n;


#define TINYNV_KPROF_LONG_NS 50000ull
#define TINYNV_KPROF_TOP 8
  uint64_t klong_n[2], klong_ns[2];
  struct { uint64_t ns; int32_t row; uint8_t first; } ktop[TINYNV_KPROF_TOP];
  tinynv_kprof_row_t *krow;
  int nkrow;
  int32_t *kindex;


  int ring_async;


  int dtod_via_compute;
  int graph_resident;
  int graph_pace;


  uint64_t graph_last_at0;
  int graph_last_n;
  uint64_t graph_chain_ns[TINYNV_GRAPH_CHAINS], graph_chain_n[TINYNV_GRAPH_CHAINS];
  tinynv_graph_rec_t *rec;


  struct { tinynv_vmap_t mem, mirror; } graph_pool[4];
  int graph_pool_n;
  uint64_t graph_records, graph_replays;
  int torn_down;
  int keepalive;
  unsigned keepalive_us;
  unsigned keepalive_min_kb;
  tinynv_vmap_t ka_flag;
  int ka_pending;
  uint64_t ka_value;


#define TINYNV_KEEPALIVE_MIN_LAUNCHES 64
  uint64_t launches_since_ka;
  uint64_t ka_launched, ka_released_chain, ka_released_wait;


  uint64_t refill_ns, refill_n, refill_max_ns, refill_bad;
#define TINYNV_REFILL_RAW 16


  uint64_t refill_raw[TINYNV_REFILL_RAW][7];
  unsigned refill_raw_n;
  uint64_t refill_raw_from;
  uint64_t refill_last_tail, refill_stuck;


  uint64_t refill_asked, refill_armed_n;


  double refill_host_t0;
  uint64_t refill_build_t0, refill_host_ns, refill_build_ns, refill_host_n;


  double refill_submit_from;
  int refill_submit_open;
  uint64_t refill_submit_ns, refill_submit_n;


  uint64_t refill_reach_ns, refill_acq_ns, refill_reach_n;


  uint64_t refill_copy_from, refill_copy_ns, refill_copy_n;

  uint64_t refill_cstart, refill_cwait_ns, refill_crun_ns, refill_cstart_n;
  uint64_t refill_reach_raw;

  uint64_t refill_prev_head, refill_period_ns, refill_period_n;

  uint64_t refill_period_dec_ns, refill_period_dec_n;


  int internal_work;
  int refill_pending;
  int refill_armed;
  uint64_t refill_from;
  uint32_t slm_per_thread;


#define TINYNV_CE_CMD_SLOTS 64
  int ce_route;
  tinynv_vmap_t ce_cmd;
  uint64_t ce_cmd_val[TINYNV_CE_CMD_SLOTS];
  uint64_t ce_reserved;
  uint64_t ce_high;
  uint64_t ce_acq_q[2];
  uint64_t ce_acq[2];
  uint64_t stage_pend_ce[2];
  uint64_t ce_n, ce_bytes;


  tinynv_exec_order_t *ord, leg;
  int ce_conservative;
  uint32_t ce_epoch;
  uint64_t chain_need_ce;
  uint64_t inline_need_ce;
  int chain_submit;


  int ce_gfx_waiting, ce_no_hostwait;
  uint64_t ce_gfx_waits;


#define TINYNV_EXEC_PARKED_MAX 8
  tinynv_vmap_t parked[TINYNV_EXEC_PARKED_MAX];
  int nparked;
} tinynv_exec_t;

int tinynv_exec_init(tinynv_gpu_t *g, tinynv_exec_t *ex);
void tinynv_exec_fini(tinynv_exec_t *ex);
void tinynv_exec_put_down(tinynv_exec_t *ex);


int tinynv_exec_sync_mode(const char *async, const char *sync, const char **why);
int tinynv_exec_chain_depth(const char *e);


int tinynv_exec_tail_release(const char *e);


int tinynv_exec_delta_delivery(const char *e);
int tinynv_exec_delta_rewind(int delivery, const char *e);


int tinynv_exec_qmd_membar(const char *e);
int tinynv_exec_qmd_invalidate(const char *e);


uint32_t tinynv_exec_inline_max(const char *e);


int tinynv_exec_download_sync_first(const char *e);


int tinynv_exec_kernel_profile(const char *e);

int tinynv_exec_ring_async(const char *e);
int tinynv_exec_dtod_via_compute(const char *e);
int tinynv_exec_graph_resident(const char *e);


int tinynv_exec_graph_begin(tinynv_exec_t *ex);
int tinynv_exec_graph_end(tinynv_exec_t *ex, tinynv_graph_rec_t **out);
int tinynv_exec_graph_launch(tinynv_exec_t *ex, tinynv_graph_rec_t *r);
void tinynv_exec_graph_free(tinynv_exec_t *ex, tinynv_graph_rec_t *r);
int tinynv_exec_keepalive(const char *e);
unsigned tinynv_exec_keepalive_us(const char *e);


unsigned tinynv_exec_keepalive_min_kb(const char *e);


int tinynv_exec_keepalive_arm(tinynv_exec_t *ex, uint64_t *flag_va);
void tinynv_exec_keepalive_release(tinynv_exec_t *ex, int by_wait);
int tinynv_exec_kernel_profile_skip(const char *e);


const char *tinynv_kernel_short_name(const char *mangled, char *out, size_t cap);

int tinynv_exec_inline_upload_mode(const char *e);

unsigned tinynv_exec_short_chain(const char *e);

unsigned tinynv_exec_pend_entries(const char *e);


uint32_t tinynv_exec_delta_gap(const char *e);


uint32_t tinynv_exec_delta_aggregate(const char *e);


int tinynv_delta_runs(const uint8_t *fresh, const uint8_t *last, uint32_t lo, uint32_t hi, uint32_t gap,
                      tinynv_delta_span_t *out, unsigned max, tinynv_delta_span_t *envelope);
int tinynv_exec_arena_dma(const char *e, int arena_vram, const char **why);


int tinynv_exec_wait(tinynv_exec_t *ex, uint64_t value, double seconds);


int tinynv_exec_reached(tinynv_exec_t *ex, uint64_t value);
int tinynv_exec_refused(tinynv_exec_t *ex);


int tinynv_exec_idle(tinynv_exec_t *ex);

int tinynv_exec_wait_yield(tinynv_exec_t *ex, uint64_t value, double seconds);
int tinynv_exec_idle_yield(tinynv_exec_t *ex);


int tinynv_exec_ce_route_init(tinynv_exec_t *ex);


void tinynv_exec_order_record(tinynv_exec_t *ex, uint64_t q[2], uint64_t *ce, uint32_t *epoch);


void tinynv_exec_order_launch(tinynv_exec_t *ex, uint64_t at);
void tinynv_exec_order_wait(tinynv_exec_t *ex, const uint64_t q[2], uint64_t ce, uint32_t epoch);
int tinynv_exec_wait_ce(tinynv_exec_t *ex, uint64_t value, double seconds);
int tinynv_exec_reached_ce(tinynv_exec_t *ex, uint64_t value);
int tinynv_exec_needs_wait(const tinynv_exec_t *ex);
void tinynv_exec_set_internal(tinynv_exec_t *ex, int on);


int tinynv_exec_stage_claim(tinynv_exec_t *ex);
int tinynv_exec_stage_idle(tinynv_exec_t *ex);
uint64_t tinynv_exec_stage_va(const tinynv_exec_t *ex);
void *tinynv_exec_stage_host(const tinynv_exec_t *ex);
size_t tinynv_exec_stage_bytes(void);


int tinynv_exec_flush(tinynv_exec_t *ex);


int tinynv_exec_copy(tinynv_exec_t *ex, uint64_t dst_va, uint64_t src_va, uint64_t bytes);
int tinynv_exec_zero(tinynv_exec_t *ex, uint64_t va, uint64_t bytes);
#define TINYNV_EXEC_ALLOC_NOMEM (-1)
#define TINYNV_EXEC_ALLOC_DIRTY (-2)
int tinynv_exec_alloc_zeroed(tinynv_exec_t *ex, uint64_t bytes, tinynv_vmap_t *out);
void tinynv_exec_release_parked(tinynv_exec_t *ex);
int tinynv_exec_upload(tinynv_exec_t *ex, uint64_t dst_va, const void *src, size_t n);
int tinynv_exec_download(tinynv_exec_t *ex, void *dst, uint64_t src_va, size_t n);


#define TINYNV_SLM_MAX_PER_THREAD (512u * 1024u)

#define TINYNV_CBUF0_MAX (64u * 1024u)

typedef struct {
  tinynv_vmap_t mem;
  tinynv_image_t layout;
} tinynv_exec_module_t;

int tinynv_exec_load(tinynv_exec_t *ex, const tinynv_cubin_t *cb, const char *kernel, tinynv_exec_module_t *out);
void tinynv_exec_unload(tinynv_mm_t *mm, tinynv_exec_module_t *m);


int tinynv_exec_run(tinynv_exec_t *ex, tinynv_exec_module_t *m, const tinynv_kernel_desc_t *k, const uint32_t grid[3],
                    const uint32_t block[3], uint32_t dyn_smem, const void *params, size_t params_len);


int tinynv_exec_launch(tinynv_exec_t *ex, uint64_t qmd_va);


int tinynv_exec_ensure_local_memory(tinynv_exec_t *ex, uint32_t per_thread);
extern uint32_t tinynv_exec_test_barriers_force;

#endif
