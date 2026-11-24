// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/flcn.h.


#ifndef TINYNV_FLCN_H
#define TINYNV_FLCN_H
#include "dev.h"
#include "fw.h"
#include "mmu.h"
#include "vbios.h"


typedef struct {
  tinynv_blob_t fw;
  tinynv_bootmem_t image;
  uint32_t code_off, code_sz, data_off, data_sz;
} tinynv_booter_t;


int tinynv_flcn_booter_parse(const uint8_t *b, size_t n, const char *which, tinynv_booter_t *out, uint8_t **image_out,
                             size_t *len_out);

typedef struct {
  tinynv_gpu_t *gpu;
  uint64_t falcon;
  uint64_t sec2;

  tinynv_bootmem_t boot_args;
  uint64_t boot_args_sysmem;

  tinynv_blob_t fmc_fw;
  tinynv_bootmem_t fmc_image;
  uint64_t fmc_sysmem;
  const uint8_t *hash, *sig, *pkey;
  size_t hash_len, sig_len, pkey_len;


  tinynv_fwsec_t fwsec;
  uint64_t frts_offset;
  tinynv_booter_t booter;
  tinynv_booter_t unload;
  tinynv_booter_t scrubber;
  int unload_staged;
  int unloaded;
} tinynv_flcn_t;


int tinynv_flcn_reset(tinynv_gpu_t *g, uint64_t base, int riscv);
void tinynv_flcn_disable_ctx_req(tinynv_dev_t *d, uint64_t base);
void tinynv_flcn_start_cpu(tinynv_dev_t *d, uint64_t base);
int tinynv_flcn_wait_cpu_halted(tinynv_dev_t *d, uint64_t base);

int tinynv_flcn_init_sw(tinynv_gpu_t *g);
int tinynv_flcn_init_hw(tinynv_gpu_t *g);
void tinynv_flcn_fini(tinynv_gpu_t *g);


int tinynv_flcn_unload_prepare(tinynv_gpu_t *g);
int tinynv_flcn_unload_hw(tinynv_gpu_t *g);

#endif
