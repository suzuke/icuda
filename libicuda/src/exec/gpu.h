// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/gpu.h.


#ifndef TINYNV_GPU_H
#define TINYNV_GPU_H
#include "dev.h"
#include "flcn.h"
#include "gsp.h"
#include "mmu.h"

struct tinynv_gpu {
  tinynv_dev_t dev;
  tinynv_mm_t mm;


  int submit_checked;


  tinynv_queue_t *staged[64];
  int nstaged;


  int ring_pending, ring_n;
  uint32_t ring_want;


  icd_tok_t ring_tok;
  int ring_tok_rc;
  tinynv_queue_t *ring_q[64];


  int submit_broken;
  char submit_why[200];
#ifdef ICUDA_TENSOR_UNLOCK

  struct {
    tinynv_bootmem_t payload, meta;
    int pending, retry, verify_after_reset;
    uint32_t expected_ss0, expected_ss1;
  } tensor;
#endif
  tinynv_flcn_t flcn;
  tinynv_gsp_t gsp;


  icd_lost_t lost;
};


enum { TINYNV_LOST_SERVER = ICD_LOST_TRANSPORT };
static inline int tinynv_gpu_lost(tinynv_gpu_t *g) { return atomic_load(&g->lost.kind); }


int tinynv_gpu_lose(tinynv_gpu_t *g, const char *found_by, int b0_all_ones);


int tinynv_gpu_probe(tinynv_gpu_t *g, const char *found_by);

int tinynv_gpu_lost_fail(tinynv_gpu_t *g);

int tinynv_gpu_note_transport(tinynv_gpu_t *g, const char *found_by);


int tinynv_gpu_open(tinynv_gpu_t *g, icd_dev_t *pci);


int tinynv_gpu_init_sw(tinynv_gpu_t *g);


int tinynv_gpu_init_hw(tinynv_gpu_t *g);


int tinynv_gpu_boot_firmware(tinynv_gpu_t *g);


int tinynv_gpu_unload(tinynv_gpu_t *g);


int tinynv_gpu_close(tinynv_gpu_t *g);

#endif
