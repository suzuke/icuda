// Ported from macuda 4dfe821 cuda-shim/include/tinynv.h.


#ifndef TINYNV_H
#define TINYNV_H
// Mirrors tinygrad's ops_nv: module_load≈NVProgram, malloc/memcpy≈NVAllocator, event≈timeline signal.
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct tinynv_device* tinynv_device_t;
typedef struct tinynv_module* tinynv_module_t;
typedef struct tinynv_kernel* tinynv_kernel_t;
typedef struct tinynv_stream* tinynv_stream_t;
typedef struct tinynv_event*  tinynv_event_t;
typedef uint64_t tinynv_devptr_t;

typedef enum { TINYNV_OK=0, TINYNV_ERR_NODEV, TINYNV_ERR_OOM, TINYNV_ERR_LAUNCH, TINYNV_ERR_INVALID, TINYNV_ERR_DRIVER, TINYNV_ERR_UNSUPPORTED } tinynv_status_t;


const char *tinynv_last_error(void);


const char *tinynv_build_id(void);


tinynv_status_t tinynv_init(void);
int             tinynv_device_count(void);
tinynv_status_t tinynv_device_get(tinynv_device_t* out, int ordinal);

typedef struct {
  char name[256]; int cc_major, cc_minor; int sm_count; int warp_size;
  size_t total_mem; int max_threads_per_block; int max_shared_per_block; int max_shared_per_sm;
} tinynv_device_props_t;
tinynv_status_t tinynv_device_props(tinynv_device_t, tinynv_device_props_t* out);


tinynv_status_t tinynv_device_cc(tinynv_device_t, unsigned *cc);


tinynv_status_t tinynv_module_load(tinynv_device_t, const void* cubin, size_t len, tinynv_module_t* out);
tinynv_status_t tinynv_module_unload(tinynv_module_t);
tinynv_status_t tinynv_get_kernel(tinynv_module_t, const char* name, tinynv_kernel_t* out);


typedef struct { int num_params; int param_base; struct { int offset, size; } params[64]; int regs, static_smem; int max_threads;
                 unsigned attr_reported; int const_size_bytes, local_size_bytes, ptx_version, cache_mode_ca;
                 int cluster_size_must_be_set, required_cluster[3]; } tinynv_kernel_info_t;
tinynv_status_t tinynv_kernel_info(tinynv_kernel_t, tinynv_kernel_info_t* out);


#define TINYNV_DEVPTR_ALIGN 256
tinynv_status_t tinynv_malloc(tinynv_device_t, size_t, tinynv_devptr_t* out);
tinynv_status_t tinynv_free(tinynv_device_t, tinynv_devptr_t);
tinynv_status_t tinynv_memcpy_htod(tinynv_stream_t, tinynv_devptr_t dst, const void* src, size_t);
tinynv_status_t tinynv_memcpy_dtoh(tinynv_stream_t, void* dst, tinynv_devptr_t src, size_t);
tinynv_status_t tinynv_memcpy_dtod(tinynv_stream_t, tinynv_devptr_t dst, tinynv_devptr_t src, size_t);
tinynv_status_t tinynv_memset(tinynv_stream_t, tinynv_devptr_t dst, int value, size_t);

tinynv_status_t tinynv_host_alloc(tinynv_device_t, size_t, void** out);
tinynv_status_t tinynv_host_free(tinynv_device_t, void*);


tinynv_status_t tinynv_stream_create(tinynv_device_t, tinynv_stream_t* out);
tinynv_status_t tinynv_stream_destroy(tinynv_stream_t);


void tinynv_stream_set_legacy(tinynv_stream_t, int legacy);
tinynv_status_t tinynv_stream_sync(tinynv_stream_t);


int tinynv_stream_needs_wait(tinynv_stream_t);


tinynv_status_t tinynv_stream_flush(tinynv_stream_t);


tinynv_status_t tinynv_set_download_kernel(tinynv_device_t, tinynv_kernel_t,
                                           unsigned block_threads, unsigned bytes_per_thread);


tinynv_status_t tinynv_set_keepalive_kernel(tinynv_device_t, tinynv_kernel_t);


typedef struct tinynv_graph *tinynv_graph_t;
tinynv_status_t tinynv_graph_begin(tinynv_stream_t);
tinynv_status_t tinynv_graph_end(tinynv_stream_t, tinynv_graph_t *out);
tinynv_status_t tinynv_graph_launch(tinynv_stream_t, tinynv_graph_t);
void tinynv_graph_free(tinynv_stream_t, tinynv_graph_t);
tinynv_status_t tinynv_event_create(tinynv_device_t, tinynv_event_t* out);
tinynv_status_t tinynv_event_record(tinynv_event_t, tinynv_stream_t);
tinynv_status_t tinynv_event_sync(tinynv_event_t);


tinynv_status_t tinynv_event_query(tinynv_event_t, int *complete);
tinynv_status_t tinynv_event_destroy(tinynv_event_t);


tinynv_status_t tinynv_event_elapsed(float *ms, tinynv_event_t start, tinynv_event_t end);


tinynv_status_t tinynv_mem_info(tinynv_device_t, uint64_t *free_bytes, uint64_t *total_bytes);


int tinynv_device_copy_route(tinynv_device_t, unsigned *engine_type, unsigned *runlist);


tinynv_status_t tinynv_get_global(tinynv_module_t, const char *name, tinynv_devptr_t *addr, size_t *size);
tinynv_status_t tinynv_stream_wait_event(tinynv_stream_t, tinynv_event_t);

tinynv_status_t tinynv_launch(tinynv_stream_t, tinynv_kernel_t,
                              unsigned gx, unsigned gy, unsigned gz,
                              unsigned bx, unsigned by, unsigned bz,
                              unsigned dyn_smem, const void* params, size_t params_len);


typedef struct {
  int gpu_temp_ok, mem_temp_ok, power_ok, limit_ok, clock_ok, util_ok, pstate_ok, throttle_ok;
  double gpu_temp_c, mem_temp_c;
  unsigned gpu_power_mw, mem_power_mw;
  unsigned power_limit_mw;
  unsigned graphics_mhz, memory_mhz, video_mhz, sm_mhz;
  unsigned gpu_busy_pct, mem_busy_pct;
  unsigned pstate;
  unsigned throttle;
} tinynv_sensors_t;

tinynv_status_t tinynv_sensors(tinynv_device_t, tinynv_sensors_t* out);

int tinynv_device_gsp_free_heap(tinynv_device_t, uint64_t* out);


int tinynv_device_wpr2_range(tinynv_device_t, uint64_t* base, uint64_t* limit, uint64_t* vram, uint64_t* managed_end);

int tinynv_throttle_str(unsigned mask, const char** out, int max);

const char* tinynv_status_str(tinynv_status_t);


#define TINYNV_HAS_SHIM_API 1


typedef enum { TINYNV_PTR_HOST = 0, TINYNV_PTR_DEVICE = 1, TINYNV_PTR_BAD = 2 } tinynv_ptr_kind_t;
tinynv_ptr_kind_t tinynv_ptr_kind(tinynv_device_t, const void *p, size_t n);


typedef enum { TINYNV_LOST_NONE = 0, TINYNV_LOST_TRANSPORT, TINYNV_LOST_CARD, TINYNV_LOST_WINDOW } tinynv_lost_t;
tinynv_lost_t tinynv_device_lost(tinynv_device_t);


int tinynv_sm_fits(unsigned cubin_sm, unsigned card_cc);


int tinynv_module_kernel_count(tinynv_module_t);
const char *tinynv_module_kernel_name(tinynv_module_t, int i);

#ifdef __cplusplus
}
#endif
#endif
