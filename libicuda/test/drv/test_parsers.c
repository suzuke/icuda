// Written for module C (docs/audit/C-bringup.md M5, M8, L1, L2): the bring-up parsers that read firmware and ROM bytes.
//
// Every one of them runs on bytes in host memory, with no device (tinynv_elf_section; tinynv_vbios_fwsec_parse,
// tinynv_flcn_booter_parse and tinynv_gsp_bl_parse, split out for the fuzz plan). Each section has a control that must
// parse and cases the unfixed parsers accepted:
//   - elf (M8): the audit's probe (e_shoff wraps, so the bound check passes and the read runs before the blob), a
//     section whose offset + size wraps, a section header entry smaller than the fields read from it, and a class that
//     is neither ELF32 nor ELF64;
//   - fwsec (M5, L1): IMEM and DMEM load sizes past the image (the falcon would DMA beyond it, and the old u32 DMA loop
//     never ended past 0xffffff00), and the u32 sum IMEMLoadSize + InterfaceOffset wrapping to a small offset;
//   - booter (L2): an application code offset and a data size outside the payload.
// The controls are synthetic, built from the structures in vbios_structs.h and nv_structs.h, not NVIDIA's files.
#include "flcn.h"
#include "fw.h"
#include "gsp.h"
#include "tinynv_internal.h"
#include "vbios.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

// ---- elf -----------------------------------------------------------------------------------------------------------
static uint8_t elfb[0x400];
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
// a 64-bit ELF with three sections: null, .shstrtab, "image" (16 bytes at 0x300)
static void elf64(void) {
  memset(elfb, 0, sizeof elfb);
  memcpy(elfb, "\x7f" "ELF", 4);
  elfb[4] = 2; elfb[5] = 1; elfb[6] = 1;
  put64(elfb + 0x28, 0x100);   // e_shoff
  put16(elfb + 0x3a, 64);      // e_shentsize
  put16(elfb + 0x3c, 3);       // e_shnum
  put16(elfb + 0x3e, 1);       // e_shstrndx
  memcpy(elfb + 0x200, "\0.shstrtab\0image\0", 17);
  uint8_t *sh1 = elfb + 0x100 + 64, *sh2 = elfb + 0x100 + 128;
  put32(sh1, 1); put64(sh1 + 24, 0x200); put64(sh1 + 32, 17);
  put32(sh2, 11); put64(sh2 + 24, 0x300); put64(sh2 + 32, 16);
}
static int elf_find(const char *name, const uint8_t **o, size_t *n) {
  tinynv_blob_t b = {elfb, sizeof elfb};
  return tinynv_elf_section(&b, name, o, n);
}
static void elf_cases(void) {
  const uint8_t *o = NULL;
  size_t n = 0;
  elf64();
  CHECK(!elf_find("image", &o, &n) && o == elfb + 0x300 && n == 16, "elf control: found image: %s", tinynv_last_error());

  elf64();
  put64(elfb + 0x28, 0xffffffffffffffe4ull);   // the audit's probe: shoff + 24 = 2^64 - 4
  CHECK(elf_find("image", &o, &n), "elf_shoff_wrap: refused");

  elf64();
  put64(elfb + 0x100 + 128 + 24, 0xfffffffffffffff8ull);   // image's offset + size wraps
  o = NULL;
  int rc = elf_find("image", &o, &n);
  CHECK(rc, "elf_section_wrap: refused (got %p)", (const void *)o);

  elf64();
  put16(elfb + 0x3a, 8);   // a section header of 8 bytes: the fields read from it are 24 and 32 bytes in
  CHECK(elf_find("image", &o, &n), "elf_small_shentsize: refused");

  elf64();
  elfb[4] = 7;   // neither ELFCLASS32 nor ELFCLASS64: the old reader took it as 32-bit
  CHECK(elf_find("image", &o, &n), "elf_bad_class: refused");
}

// ---- fwsec ---------------------------------------------------------------------------------------------------------
#define ROM_LEN 0x10000
static uint8_t rom[ROM_LEN];
#define DESC 0x1000
#define DESC_SIZE (TINYNV_FALCON_UCODE_DESC_V3_SIZE_44 + 0x180)
#define IMG (DESC + DESC_SIZE)
static uint32_t fuse0(void *ctx, uint32_t reg) { (void)ctx; (void)reg; return 0; }
// Two images (base, then extended at 0x800 so the extended image's offset is 0), a BIT table at 0x1b0 with one falcon
// data token, a ucode table with one FWSEC_PROD entry, its v3 descriptor and one signature, then a 0x400 byte image:
// IMEM 0x100, DMEM 0x100, the interface table at IMEM + 0, a DMEM mapper at IMEM + 0x40 whose command buffer is at
// IMEM + 0x100, and the signature slot at IMEM + 0x180.
static tinynv_falcon_ucode_desc_v3_t *build_rom(void) {
  memset(rom, 0, sizeof rom);
  for (int im = 0; im < 2; im++) {
    uint8_t *h = rom + im * 0x800;
    put16(h + TINYNV_OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR, 0x20);
    put16(h + 0x20 + TINYNV_OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN, 0x800 / TINYNV_PCI_ROM_IMAGE_BLOCK_SIZE);
    h[0x20 + TINYNV_OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE] =
        im ? TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_EXT : TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_BASE;
  }
  tinynv_bit_header_t bit = {.Signature = 0x00544942u, .HeaderSize = sizeof bit, .TokenSize = sizeof(tinynv_bit_token_t),
                             .TokenEntries = 1};
  memcpy(rom + 0x1b0, &bit, sizeof bit);
  tinynv_bit_token_t tok = {.TokenId = TINYNV_BIT_TOKEN_FALCON_DATA, .DataVersion = 2, .DataSize = 4, .DataPtr = 0x300};
  memcpy(rom + 0x1b0 + sizeof bit, &tok, sizeof tok);
  put32(rom + 0x300, 0x400);   // FalconUcodeTablePtr
  tinynv_falcon_ucode_table_hdr_t th = {.Version = 1, .HeaderSize = sizeof th, .EntrySize = sizeof(tinynv_falcon_ucode_table_entry_t),
                                        .EntryCount = 1};
  memcpy(rom + 0x400, &th, sizeof th);
  tinynv_falcon_ucode_table_entry_t te = {.ApplicationID = TINYNV_FALCON_UCODE_ENTRY_APPID_FWSEC_PROD, .DescPtr = DESC};
  memcpy(rom + 0x400 + sizeof th, &te, sizeof te);
  tinynv_falcon_ucode_desc_v3_t *d = (tinynv_falcon_ucode_desc_v3_t *)(void *)(rom + DESC);
  d->Hdr.vDesc = (uint32_t)DESC_SIZE << 16;
  d->StoredSize = 0x400;
  d->IMEMLoadSize = 0x100;
  d->DMEMLoadSize = 0x100;
  d->InterfaceOffset = 0;
  d->PKCDataOffset = 0x180;
  d->UcodeId = 1;
  d->SignatureCount = 1;
  d->SignatureVersions = 1;
  memset(rom + DESC + TINYNV_FALCON_UCODE_DESC_V3_SIZE_44, 0x5a, 0x180);
  uint8_t *img = rom + IMG;
  tinynv_falcon_app_if_hdr_t ah = {.version = 1, .headerSize = 4, .entrySize = 8, .entryCount = 1};
  memcpy(img + 0x100, &ah, sizeof ah);
  tinynv_falcon_app_if_entry_t ae = {.id = TINYNV_FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER, .dmemOffset = 0x40};
  memcpy(img + 0x100 + sizeof ah, &ae, sizeof ae);
  tinynv_falcon_dmem_mapper_t m = {.cmd_in_buffer_offset = 0x100};
  memcpy(img + 0x140, &m, sizeof m);
  return d;
}
static int fwsec(tinynv_fwsec_parsed_t *p) {
  int rc = tinynv_vbios_fwsec_parse(rom, ROM_LEN, 0x1234000, fuse0, NULL, p);
  return rc;
}
static void fwsec_cases(void) {
  tinynv_fwsec_parsed_t p;
  build_rom();
  int rc = fwsec(&p);
  CHECK(rc == 0 && p.image_len == 0x400 && p.sb_image, "fwsec control: parsed (%zu bytes): %s", p.image_len,
        rc ? tinynv_last_error() : p.sb_error);
  if (!rc) {
    uint32_t init_cmd;
    memcpy(&init_cmd, p.image + 0x140 + offsetof(tinynv_falcon_dmem_mapper_t, init_cmd), 4);
    CHECK(init_cmd == 0x15 && p.image[0x280] == 0x5a, "fwsec control: the FRTS command and the signature patched in");
    tinynv_vbios_fwsec_parsed_free(&p);
  }

  // M5: load sizes past the image. The falcon would fetch IMEM + DMEM bytes from a 0x400 byte image.
  tinynv_falcon_ucode_desc_v3_t *d = build_rom();
  d->DMEMLoadSize = 0x10000;
  rc = fwsec(&p);
  CHECK(rc != 0, "fwsec_dmem_past_image: refused");
  if (!rc) tinynv_vbios_fwsec_parsed_free(&p);

  // M5 and L1: IMEM 0xffffff00 (the old u32 DMA loop never ended), and IMEM + InterfaceOffset wrapping in u32 to 0x100,
  // so the old patch found its interface table there. The unfixed parser refused this one too, but only because the
  // mapper's offset (IMEM + a size_t) did not wrap; kept as a regression check on the load-size bound
  d = build_rom();
  d->IMEMLoadSize = 0xffffff00u;
  d->InterfaceOffset = 0x200;
  uint8_t *img = rom + IMG;
  tinynv_falcon_app_if_entry_t ae = {.id = TINYNV_FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER, .dmemOffset = 0x240};
  memcpy(img + 0x100 + 4, &ae, sizeof ae);
  d->PKCDataOffset = 0x380;
  rc = fwsec(&p);
  CHECK(rc != 0, "fwsec_imem_wrap: refused");
  if (!rc) tinynv_vbios_fwsec_parsed_free(&p);
}

// ---- booter --------------------------------------------------------------------------------------------------------
static uint8_t boot[0x2000];
// bin header at 0, hs header at 0x100, load header + one app at 0x200; payload 0x1000 bytes at 0x1000; one 0x40 byte
// signature at 0x800, patched into the payload at 0x80; code at 0x100 (0x200 bytes), data at 0x400 (0x200 bytes)
static tinynv_nvfw_hs_load_header_app_t *build_booter(tinynv_nvfw_hs_load_header_v2_t **lhp) {
  memset(boot, 0, sizeof boot);
  tinynv_nvfw_bin_hdr_t bh = {.header_offset = 0x100, .data_offset = 0x1000, .data_size = 0x1000};
  memcpy(boot, &bh, sizeof bh);
  tinynv_nvfw_hs_header_v2_t hs = {.sig_prod_offset = 0x800, .sig_prod_size = 0x40, .patch_loc = 0x180, .patch_sig = 0x184,
                                   .num_sig = 0x188, .header_offset = 0x200};
  memcpy(boot + 0x100, &hs, sizeof hs);
  put32(boot + 0x180, 0x80);   // patch_loc's value
  put32(boot + 0x184, 0);      // patch_sig's value
  put32(boot + 0x188, 1);      // num_sig's value
  tinynv_nvfw_hs_load_header_v2_t *lh = (void *)(boot + 0x200);
  lh->os_data_offset = 0x400;
  lh->os_data_size = 0x200;
  lh->num_apps = 1;
  tinynv_nvfw_hs_load_header_app_t *app = (void *)(boot + 0x200 + sizeof *lh);
  app->offset = 0x100;
  app->size = 0x200;
  memset(boot + 0x800, 0xa5, 0x40);
  *lhp = lh;
  return app;
}
static void booter_cases(void) {
  tinynv_booter_t b;
  uint8_t *image = NULL;
  size_t len = 0;
  tinynv_nvfw_hs_load_header_v2_t *lh;
  tinynv_nvfw_hs_load_header_app_t *app = build_booter(&lh);
  memset(&b, 0, sizeof b);
  int rc = tinynv_flcn_booter_parse(boot, sizeof boot, "test", &b, &image, &len);
  CHECK(rc == 0 && len == 0x1000 && image && image[0x80] == 0xa5 && b.code_off == 0x100 && b.data_sz == 0x200,
        "booter control: parsed: %s", rc ? tinynv_last_error() : "");
  free(image);

  app = build_booter(&lh);
  app->offset = 0x10000;   // code past the 0x1000 byte payload
  image = NULL;
  rc = tinynv_flcn_booter_parse(boot, sizeof boot, "test", &b, &image, &len);
  CHECK(rc != 0, "booter_code_outside: refused");
  free(image);

  app = build_booter(&lh);
  lh->os_data_size = 0xfffffff0u;   // data running past the payload
  image = NULL;
  rc = tinynv_flcn_booter_parse(boot, sizeof boot, "test", &b, &image, &len);
  CHECK(rc != 0, "booter_data_outside: refused");
  free(image);
}

int main(void) {
  elf_cases();
  fwsec_cases();
  booter_cases();
  printf(fails ? "parsers: %d of %d checks failed\n" : "parsers: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
