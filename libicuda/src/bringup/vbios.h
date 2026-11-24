// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/vbios.h.


#ifndef TINYNV_VBIOS_H
#define TINYNV_VBIOS_H
#include "mmu.h"
#include "nv_structs.h"
#include "vbios_structs.h"

typedef struct tinynv_gpu tinynv_gpu_t;

typedef struct {
  tinynv_falcon_ucode_desc_v3_t desc;
  tinynv_bootmem_t image;
  size_t image_len;
  uint8_t *sb_image;
  char sb_error[160];
} tinynv_fwsec_t;


int tinynv_vbios_fwsec_frts(tinynv_gpu_t *g, uint64_t frts_offset, tinynv_fwsec_t *out);


typedef uint32_t (*tinynv_fuse_rd_t)(void *ctx, uint32_t reg);
typedef struct {
  tinynv_falcon_ucode_desc_v3_t desc;
  uint8_t *image;
  uint8_t *sb_image;
  size_t image_len;
  char sb_error[160];
} tinynv_fwsec_parsed_t;
int tinynv_vbios_fwsec_parse(const uint8_t *rom, size_t rom_len, uint64_t frts_offset, tinynv_fuse_rd_t fuse_rd,
                             void *ctx, tinynv_fwsec_parsed_t *out);
void tinynv_vbios_fwsec_parsed_free(tinynv_fwsec_parsed_t *p);
void tinynv_vbios_fwsec_free(tinynv_gpu_t *g, tinynv_fwsec_t *f);
#endif
