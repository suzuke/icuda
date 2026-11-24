// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/vbios.c.


#include "vbios.h"
#include "fwsec_signature.h"
#include "gpu.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define VBIOS_MMIO_BASE 0x00300000u
#define VBIOS_SIZE 0x00100000u
#define BIT_HEADER_OFFSET 0x1b0
#define BIT_SIGNATURE 0x00544942u
#define FWSEC_FRTS_CMD 0x15
#define FWSEC_SB_CMD 0x19
#define FWSEC_SIG_BYTES 0x180


static int rom_get(const uint8_t *rom, size_t rom_len, size_t off, void *dst, size_t n, const char *what) {
  if (off > rom_len || n > rom_len - off) {
    tinynv_fail("the vbios %s is at %#zx+%#zx, past the %#zx byte rom", what, off, n, rom_len);
    return -1;
  }
  memcpy(dst, rom + off, n);
  return 0;
}


// Reproduced from the oracle including its arithmetic
static int find_expansion_rom(const uint8_t *rom, size_t rom_len, size_t *out) {
  size_t off = 0, block_size = 0;
  int saw_base = 0;
  for (int image = 0; image < 64; image++) {
    uint16_t pci_blck, img_blocks;
    uint8_t code_type;
    if (rom_get(rom, rom_len, off + TINYNV_OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR, &pci_blck, 2, "rom data structure pointer")) return -1;
    if (rom_get(rom, rom_len, off + pci_blck + TINYNV_OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN, &img_blocks, 2, "image length")) return -1;
    if (rom_get(rom, rom_len, off + pci_blck + TINYNV_OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE, &code_type, 1, "code type")) return -1;
    size_t img_len = (size_t)img_blocks * TINYNV_PCI_ROM_IMAGE_BLOCK_SIZE;

    if (code_type == TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_BASE) { block_size = img_len; saw_base = 1; }
    else if (code_type == TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_EXT) {


      if (!saw_base) return tinynv_fail("the vbios extended image comes before the base image, so its offset cannot be measured");
      if (block_size > off) return tinynv_fail("the vbios base image is %#zx bytes but the extended one is at %#zx", block_size, off);
      *out = off - block_size;
      return 0;
    }
    if (!img_len) return tinynv_fail("a vbios image declares zero length, so the walk cannot advance");
    off += img_len;
  }
  return tinynv_fail("no extended image in the first 64 images of the vbios");
}


static int find_fwsec_desc(const uint8_t *rom, size_t rom_len, size_t exp_off, size_t *desc_off, size_t *desc_size) {
  tinynv_bit_header_t bit = {0};
  if (rom_get(rom, rom_len, BIT_HEADER_OFFSET, &bit, sizeof bit, "bit header")) return -1;
  if (bit.Signature != BIT_SIGNATURE)
    return tinynv_fail("the bit table at %#x has signature %#x, not %#x: this is not a vbios this driver can read",
                       BIT_HEADER_OFFSET, bit.Signature, BIT_SIGNATURE);

  for (unsigned i = 0; i < bit.TokenEntries; i++) {
    tinynv_bit_token_t tok = {0};
    if (rom_get(rom, rom_len, BIT_HEADER_OFFSET + bit.HeaderSize + (size_t)i * bit.TokenSize, &tok, sizeof tok, "bit token")) return -1;
    if (tok.TokenId != TINYNV_BIT_TOKEN_FALCON_DATA || tok.DataVersion != 2 || tok.DataSize < TINYNV_BIT_DATA_FALCON_DATA_V2_SIZE_4) continue;

    tinynv_bit_falcon_data_t fd = {0};
    if (rom_get(rom, rom_len, tok.DataPtr & 0xffff, &fd, sizeof fd, "falcon data token")) return -1;
    size_t table = exp_off + fd.FalconUcodeTablePtr;

    tinynv_falcon_ucode_table_hdr_t hdr = {0};
    if (rom_get(rom, rom_len, table, &hdr, sizeof hdr, "falcon ucode table header")) return -1;
    for (unsigned j = 0; j < hdr.EntryCount; j++) {
      tinynv_falcon_ucode_table_entry_t ent = {0};
      if (rom_get(rom, rom_len, table + hdr.HeaderSize + (size_t)j * hdr.EntrySize, &ent, sizeof ent, "falcon ucode table entry")) return -1;
      if (ent.ApplicationID != TINYNV_FALCON_UCODE_ENTRY_APPID_FWSEC_PROD) continue;

      tinynv_falcon_ucode_desc_hdr_t dh = {0};
      if (rom_get(rom, rom_len, exp_off + ent.DescPtr, &dh, sizeof dh, "falcon ucode descriptor header")) return -1;
      *desc_off = exp_off + ent.DescPtr;
      *desc_size = dh.vDesc >> 16;
      if (*desc_size < TINYNV_FALCON_UCODE_DESC_V3_SIZE_44)
        return tinynv_fail("the fwsec descriptor declares %#zx bytes, less than the %#x byte v3 layout", *desc_size,
                           TINYNV_FALCON_UCODE_DESC_V3_SIZE_44);
      return 0;
    }
  }
  return tinynv_fail("no production fwsec image in the vbios falcon ucode table");
}


static int fwsec_patch(uint8_t *image, size_t image_len, const tinynv_falcon_ucode_desc_v3_t *desc, uint32_t cmd_id,
                       uint64_t frts_offset, const uint8_t *sig) {


  tinynv_fwsec_frts_cmd_t cmd;
  memset(&cmd, 0, sizeof cmd);
  cmd.readVbiosDesc.version = 1;
  cmd.readVbiosDesc.size = sizeof cmd.readVbiosDesc;
  cmd.readVbiosDesc.flags = 2;
  cmd.frtsRegionDesc.version = 1;
  cmd.frtsRegionDesc.size = sizeof cmd.frtsRegionDesc;
  cmd.frtsRegionDesc.frtsRegionOffset4K = (uint32_t)(frts_offset >> 12);
  cmd.frtsRegionDesc.frtsRegionSize = 0x100;
  cmd.frtsRegionDesc.frtsRegionMediaType = 2;


  size_t app_hdr_off = (size_t)desc->IMEMLoadSize + desc->InterfaceOffset;
  tinynv_falcon_app_if_hdr_t app;
  if (app_hdr_off > image_len || sizeof app > image_len - app_hdr_off) return tinynv_fail("the fwsec interface table is outside its own image");
  memcpy(&app, image + app_hdr_off, sizeof app);

  size_t dmem_offset = 0;
  int found_mapper = 0;
  for (unsigned i = 0; i < app.entryCount; i++) {
    tinynv_falcon_app_if_entry_t e;
    size_t eo = app_hdr_off + sizeof app + (size_t)i * sizeof e;
    if (eo > image_len || sizeof e > image_len - eo) return tinynv_fail("a fwsec interface entry is outside its own image");
    memcpy(&e, image + eo, sizeof e);
    if (e.id == TINYNV_FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER) { dmem_offset = e.dmemOffset; found_mapper = 1; }
  }
  if (!found_mapper) return tinynv_fail("the fwsec image declares no dmem mapper, so there is nowhere to put the command");

  tinynv_falcon_dmem_mapper_t mapper;
  size_t mapper_off = (size_t)desc->IMEMLoadSize + dmem_offset;
  if (mapper_off > image_len || sizeof mapper > image_len - mapper_off) return tinynv_fail("the fwsec dmem mapper is outside its own image");
  memcpy(&mapper, image + mapper_off, sizeof mapper);
  mapper.init_cmd = cmd_id;
  memcpy(image + mapper_off, &mapper, sizeof mapper);

  size_t cmd_off = (size_t)desc->IMEMLoadSize + mapper.cmd_in_buffer_offset;
  size_t cmd_len = cmd_id == FWSEC_FRTS_CMD ? sizeof cmd : sizeof cmd.readVbiosDesc;
  if (cmd_off > image_len || cmd_len > image_len - cmd_off) return tinynv_fail("the fwsec command buffer is outside its own image");
  memcpy(image + cmd_off, &cmd, cmd_len);

  size_t pkc_off = (size_t)desc->IMEMLoadSize + desc->PKCDataOffset;
  if (pkc_off > image_len || FWSEC_SIG_BYTES > image_len - pkc_off) return tinynv_fail("the fwsec signature slot is outside its own image");
  memcpy(image + pkc_off, sig, FWSEC_SIG_BYTES);
  return 0;
}


int tinynv_vbios_fwsec_parse(const uint8_t *rom, size_t rom_len, uint64_t frts_offset, tinynv_fuse_rd_t fuse_rd,
                             void *ctx, tinynv_fwsec_parsed_t *out) {
  memset(out, 0, sizeof *out);
  int rc = -1;
  size_t exp_off = 0, desc_off = 0, desc_size = 0;
  uint8_t *image = NULL, *sb = NULL;
  if (find_expansion_rom(rom, rom_len, &exp_off)) goto done;
  if (find_fwsec_desc(rom, rom_len, exp_off, &desc_off, &desc_size)) goto done;
  if (rom_get(rom, rom_len, desc_off, &out->desc, sizeof out->desc, "fwsec descriptor")) goto done;


  size_t sig_len = desc_size - TINYNV_FALCON_UCODE_DESC_V3_SIZE_44;
  size_t sig_off = desc_off + TINYNV_FALCON_UCODE_DESC_V3_SIZE_44;
  if (sig_len < FWSEC_SIG_BYTES) { tinynv_fail("the fwsec signature block is %#zx bytes, under the %#x the boot rom reads", sig_len, FWSEC_SIG_BYTES); goto done; }


  unsigned uid = out->desc.UcodeId;
  if (!uid || uid > 16) { tinynv_fail("invalid FWSEC ucode id %u", uid); goto done; }
  uint32_t fuse = fuse_rd(ctx, 0x008241c0u + 4u * (uid - 1));
  unsigned version, index;
  if (tinynv_fwsec_signature(fuse, out->desc.SignatureVersions, out->desc.SignatureCount,
                            sig_len, sig_off, rom_len, &version, &index)) {
    tinynv_fail("FWSEC fuse %#x has no valid signature in mask %#x/count %u or signature bounds are invalid",
                fuse, out->desc.SignatureVersions, out->desc.SignatureCount); goto done;
  }
  size_t selected = (size_t)index * FWSEC_SIG_BYTES;
  fprintf(stderr, "tinynv: FWSEC fuse %#x version %u, signature %u/%u\n",
          fuse, version, index, out->desc.SignatureCount);
  const uint8_t *sig = rom + sig_off + selected;

  size_t image_len = ((size_t)out->desc.StoredSize + 0xff) & ~(size_t)0xff;


  if (out->desc.IMEMLoadSize >= image_len || out->desc.DMEMLoadSize > image_len - out->desc.IMEMLoadSize) {
    tinynv_fail("the fwsec descriptor loads %#x bytes of code and %#x of data from a %#zx byte image",
                out->desc.IMEMLoadSize, out->desc.DMEMLoadSize, image_len);
    goto done;
  }


  if (desc_off + desc_size > rom_len || image_len > rom_len - desc_off - desc_size) {
    tinynv_fail("the fwsec image (%#zx bytes at %#zx) runs past the %#zx byte rom", image_len, desc_off + desc_size, rom_len);
    goto done;
  }
  if (!(image = malloc(image_len ? image_len : 1))) { tinynv_fail("no memory for the fwsec image"); goto done; }
  if (rom_get(rom, rom_len, desc_off + desc_size, image, image_len, "fwsec image")) goto done;


  if ((sb = malloc(image_len ? image_len : 1))) {
    memcpy(sb, image, image_len);
    if (fwsec_patch(sb, image_len, &out->desc, FWSEC_SB_CMD, 0, sig)) {
      snprintf(out->sb_error, sizeof out->sb_error, "%s", tinynv_last_error());
      free(sb);
      sb = NULL;
    }
  } else snprintf(out->sb_error, sizeof out->sb_error, "no memory for the fwsec-sb image");

  if (fwsec_patch(image, image_len, &out->desc, FWSEC_FRTS_CMD, frts_offset, sig)) goto done;
  out->image = image;
  out->image_len = image_len;
  out->sb_image = sb;
  image = sb = NULL;
  rc = 0;

done:
  free(sb);
  free(image);
  return rc;
}

void tinynv_vbios_fwsec_parsed_free(tinynv_fwsec_parsed_t *p) {
  free(p->image);
  free(p->sb_image);
  memset(p, 0, sizeof *p);
}

static uint32_t fuse_from_card(void *ctx, uint32_t reg) { return tinynv_rd32(ctx, reg); }

int tinynv_vbios_fwsec_frts(tinynv_gpu_t *g, uint64_t frts_offset, tinynv_fwsec_t *out) {
  memset(out, 0, sizeof *out);
  uint8_t *rom = malloc(VBIOS_SIZE);
  if (!rom) return tinynv_fail("no memory for the vbios image");
  nv_rd_block(&g->dev.mmio, VBIOS_MMIO_BASE, rom, VBIOS_SIZE);
  tinynv_fwsec_parsed_t p;
  int rc = tinynv_vbios_fwsec_parse(rom, VBIOS_SIZE, frts_offset, fuse_from_card, &g->dev, &p);
  free(rom);
  if (rc) return -1;
  out->desc = p.desc;
  snprintf(out->sb_error, sizeof out->sb_error, "%s", p.sb_error);

  if (tinynv_alloc_boot_mem(&g->mm, p.image_len, p.image, 0, &out->image)) { tinynv_vbios_fwsec_parsed_free(&p); return -1; }
  out->image_len = p.image_len;
  out->sb_image = p.sb_image;
  p.sb_image = NULL;
  tinynv_vbios_fwsec_parsed_free(&p);
  return 0;
}

void tinynv_vbios_fwsec_free(tinynv_gpu_t *g, tinynv_fwsec_t *f) {
  if (f->image.size) tinynv_free_boot_mem(&g->mm, &f->image);
  free(f->sb_image);
  memset(f, 0, sizeof *f);
}
