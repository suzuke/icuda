// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/vbios.h.
// Audit: docs/audit/C-bringup.md (vbios.c).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// The card's own VBIOS, and the FWSEC image inside it.
#ifndef TINYNV_VBIOS_H
#define TINYNV_VBIOS_H
#include "mmu.h"
#include "nv_structs.h"
#include "vbios_structs.h"

typedef struct tinynv_gpu tinynv_gpu_t;

typedef struct {
  tinynv_falcon_ucode_desc_v3_t desc; // what the falcon launch needs: load sizes, bases, the signature's offset
  tinynv_bootmem_t image;             // the FRTS image, in video memory where the falcon's DMA can reach it
  size_t image_len;                   // how many bytes of it are the image
  uint8_t *sb_image;                  // the same image patched for SB, host memory only until the unload uses it
  char sb_error[160];                 // why there is no sb_image, if there is not
} tinynv_fwsec_t;

// Read the card's VBIOS, find the production FWSEC image, patch it to run the FRTS command for a region at
// `frts_offset`, and place it in video memory. On success `out` owns the image until tinynv_vbios_fwsec_free.
// A second copy patched for the SB command (put the pre-OS applications back, run at unload just before booter_unload
// tears the region down) is kept in host memory; see tinynv_flcn_unload_prepare.
int tinynv_vbios_fwsec_frts(tinynv_gpu_t *g, uint64_t frts_offset, tinynv_fwsec_t *out);

// The parse alone, over a ROM image in host memory (no device, no video memory): the fuzz harness's entry (F1). The
// rollback fuse is read through `fuse_rd(ctx, register)` at the point the signature is chosen.
typedef uint32_t (*tinynv_fuse_rd_t)(void *ctx, uint32_t reg);
typedef struct {
  tinynv_falcon_ucode_desc_v3_t desc;
  uint8_t *image;      // patched for FRTS, image_len bytes, owned
  uint8_t *sb_image;   // patched for SB, owned, or NULL with sb_error saying why
  size_t image_len;
  char sb_error[160];
} tinynv_fwsec_parsed_t;
int tinynv_vbios_fwsec_parse(const uint8_t *rom, size_t rom_len, uint64_t frts_offset, tinynv_fuse_rd_t fuse_rd,
                             void *ctx, tinynv_fwsec_parsed_t *out);
void tinynv_vbios_fwsec_parsed_free(tinynv_fwsec_parsed_t *p);
void tinynv_vbios_fwsec_free(tinynv_gpu_t *g, tinynv_fwsec_t *f);
#endif
