// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/gsp.h.


#ifndef TINYNV_GSP_H
#define TINYNV_GSP_H
#include "fw.h"
#include "mmu.h"
#include "nv_structs.h"
#include "gspq.h"

typedef struct tinynv_gpu tinynv_gpu_t;


typedef struct tinynv_queue {
  uint32_t channel, object, token, entries;
  uint64_t ring_va, gpput_off;
  uint64_t put;
  tinynv_vmap_t notifier;
  tinynv_vmap_t grctx[3];
} tinynv_queue_t;

typedef struct {
  tinynv_gpu_t *gpu;


  tinynv_bootmem_t queues, rm_args;


  tinynv_vmap_t rusd_mem;
  uint32_t rusd_obj;
  int rusd_armed;
  uint64_t rm_args_sysmem, cmd_q_off, queue_size;
  tinynv_rpcq_t cmd_q, stat_q;
  int err_state;
  int up;
  int init_timed_out;


  uint32_t err_fn;
  uint32_t err_len;
  uint8_t err_head[64];


  int fault_reported;


  int fault_have;
  uint64_t fault_va;
  uint32_t fault_type, fault_access;
  int fault_sm_have;
  uint32_t fault_sm_esr;
  uint32_t cpu_seq_requests;
  uint32_t cpu_seq_saved[8];


  int rpc_desync;


  uint32_t next_handle, priv_root, device, subdevice, vaspace;
  uint32_t nengines, engines[TINYNV_FIFO_DEVICE_ENTRIES], runlists[TINYNV_FIFO_DEVICE_ENTRIES];


  uint32_t ce_group, ce_ctxshare, ce_runlist, ce_engine;


  int ce_route_asked, ce_alloc_ok, ce_ready;


  uint32_t last_ctrl_status;


  uint32_t last_alloc_status, alloc_refused;
  tinynv_queue_t ce_copy_q;
  uint64_t gr_size, patch_size;
  uint64_t reserved_va;
  int reserved_levels;


  tinynv_vmap_t gpfifo, ramfc;
  tinynv_bootmem_t mthdbuf;
  uint32_t channel, channel_runlist;


  tinynv_vmap_t grctx[12];
  int ngrctx;


  uint32_t compute_obj, dma_copy_obj;


  uint32_t user_root, user_device, user_subdevice, user_virtmem;
  uint32_t user_vaspace, user_group, user_ctxshare;


  uint32_t copy_ctxshare;


  uint32_t max_gpcs, max_tpc_per_gpc, max_sm_per_tpc, max_warps_per_sm, sm_version, num_tpcs;

  tinynv_vmap_t scratch;
  tinynv_vmap_t staging;


  tinynv_vmap_t fifo_mem;
  tinynv_queue_t compute_q, copy_q;
  uint32_t user_debugger;


  tinynv_bootmem_t logbuf, libos_args;
  uint64_t libos_args_sysmem;


  tinynv_blob_t gsp_fw, bl_fw;
  tinynv_bootmem_t radix3, signature, bootloader;
  size_t gsp_image_size, bootloader_size;
  tinynv_riscv_ucode_desc_t bl_desc;


  tinynv_bootmem_t wpr_meta;
  uint64_t wpr_meta_sysmem;
} tinynv_gsp_t;


int tinynv_gsp_init_sw(tinynv_gpu_t *g);


int tinynv_gsp_init_hw(tinynv_gpu_t *g);

int tinynv_gsp_unload(tinynv_gpu_t *g);


int tinynv_gsp_init_objects(tinynv_gpu_t *g);


int tinynv_gsp_init_channel(tinynv_gpu_t *g);


int tinynv_gsp_poll(tinynv_gpu_t *g);


int tinynv_gsp_bl_parse(const uint8_t *b, size_t n, tinynv_riscv_ucode_desc_t *desc, const uint8_t **data, size_t *data_len);


int tinynv_gsp_init_gr_context(tinynv_gpu_t *g);


int tinynv_gsp_open_client(tinynv_gpu_t *g);


int tinynv_gsp_init_queues(tinynv_gpu_t *g);


int tinynv_gsp_free_heap(tinynv_gpu_t *g, uint64_t *out);

int tinynv_gsp_control_status_fatal(uint32_t cmd, uint32_t status);

int tinynv_gsp_sensors_init(tinynv_gpu_t *g, uint64_t poll_mask, uint32_t freq_ms);


int tinynv_gsp_sensors_read(tinynv_gpu_t *g, tinynv_rusd_t *out);

void tinynv_gsp_fini(tinynv_gpu_t *g);


static inline uint32_t tinynv_ce_route_pick(const uint32_t *engines, const uint32_t *runlists, uint32_t n,
                                            uint32_t compute_runlist) {
  for (uint32_t t = 0x9; t <= 0x12; t++)
    for (uint32_t i = 0; i < n; i++)
      if (engines[i] == t && runlists[i] != compute_runlist) return t;
  return 0;
}

#endif
