// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/submit.h.


#ifndef TINYNV_SUBMIT_H
#define TINYNV_SUBMIT_H
#include <stdint.h>


#define TINYNV_DOORBELL (0xbb0000ull + 0x90)


typedef struct tinynv_gpu tinynv_gpu_t;
typedef struct tinynv_queue tinynv_queue_t;


int tinynv_submit_stage(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords);
int tinynv_submit_ring(tinynv_gpu_t *g);


int tinynv_submit_ring_send(tinynv_gpu_t *g);
int tinynv_submit_ring_complete(tinynv_gpu_t *g);


typedef struct { uint32_t *words, n, cap; } tinynv_cmdbuf_t;

int tinynv_cmd_method(tinynv_cmdbuf_t *c, uint32_t subc, uint32_t mthd, const uint32_t *vals, uint32_t n);
int tinynv_cmd_wait(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);
int tinynv_cmd_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);

int tinynv_cmd_copy_release(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);


int tinynv_cmd_release_ts(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value, int timestamp);

int tinynv_cmd_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);

int tinynv_cmd_release_clocked(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);

int tinynv_cmd_copy_timestamp(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t value);


#define TINYNV_INLINE_MAX 32764


int tinynv_cmd_inline_upload(tinynv_cmdbuf_t *c, uint64_t dst, const void *src, uint32_t n);

#define TINYNV_INLINE_DWORDS(n) (8u + (uint32_t)(n) / 4u)
int tinynv_cmd_memory_barrier(tinynv_cmdbuf_t *c);


typedef struct { uint32_t num_gpcs, num_tpc_per_gpc, num_sm_per_tpc, max_warps_per_sm; } tinynv_die_t;
uint64_t tinynv_local_memory_size(const tinynv_die_t *die, uint32_t slm_per_thread, uint64_t *bytes_per_tpc);
int tinynv_cmd_local_memory(tinynv_cmdbuf_t *c, uint64_t addr, uint64_t bytes_per_tpc);
int tinynv_cmd_set_object(tinynv_cmdbuf_t *c, uint32_t subc, uint32_t cls);
int tinynv_cmd_shader_window(tinynv_cmdbuf_t *c, int shared, uint64_t window);
int tinynv_cmd_compute_setup(tinynv_cmdbuf_t *c, uint64_t sem_addr, uint64_t sem_value, uint32_t compute_class,
                             uint64_t local_window, uint64_t shared_window);
int tinynv_cmd_copy_setup(tinynv_cmdbuf_t *c, uint64_t sem_addr, uint64_t sem_value, uint32_t copy_class);


int tinynv_cmd_copy(tinynv_cmdbuf_t *c, uint64_t dst, uint64_t src, uint64_t bytes);
int tinynv_cmd_dma_signal(tinynv_cmdbuf_t *c, uint64_t addr, uint32_t value);
int tinynv_cmd_dma_timestamp(tinynv_cmdbuf_t *c, uint64_t addr);


int tinynv_cmd_launch(tinynv_cmdbuf_t *c, uint64_t qmd_addr);


uint64_t tinynv_ring_entry(uint64_t cmdbuf_va, uint32_t dwords);
int tinynv_submit(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t cmdbuf_va, uint32_t dwords);


void tinynv_queue_state(tinynv_gpu_t *g, tinynv_queue_t *q, uint32_t *get, uint32_t *put, uint64_t *published);

uint64_t tinynv_ring_entry_read(tinynv_gpu_t *g, tinynv_queue_t *q, uint64_t slot);

#endif
