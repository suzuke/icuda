// Synthetic seeds for module C's fuzz targets (libicuda/test/fuzz). No NVIDIA ROM or firmware is in this tree, so every
// seed is built here from the structures the parsers read: one well-formed input per target (often several), which is
// what lets the fuzzer reach past the first check. usage: seeds DIR  (writes DIR/<target>/seed-N)
#include "flcn.h"
#include "gsp.h"
#include "gspq.h"
#include "gspseq.h"
#include "vbios.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *root;
static void out(const char *target, int n, const void *p, size_t len) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", root, target);
  mkdir(path, 0755);
  snprintf(path, sizeof path, "%s/%s/seed-%d", root, target, n);
  FILE *f = fopen(path, "wb");
  if (!f || fwrite(p, 1, len, f) != len) { perror(path); exit(1); }
  fclose(f);
}
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void elf(void) {
  static uint8_t b[1 + 0x400];
  for (int cls = 1; cls <= 2; cls++) {
    memset(b, 0, sizeof b);
    b[0] = 2;   // "image"
    uint8_t *e = b + 1;
    memcpy(e, "\x7f" "ELF", 4);
    e[4] = (uint8_t)cls; e[5] = 1; e[6] = 1;
    int is64 = cls == 2;
    size_t ent = is64 ? 64 : 40, o_off = is64 ? 24 : 16, o_size = is64 ? 32 : 20;
    if (is64) { put64(e + 0x28, 0x100); put16(e + 0x3a, 64); put16(e + 0x3c, 3); put16(e + 0x3e, 1); }
    else { put32(e + 0x20, 0x100); put16(e + 0x2e, 40); put16(e + 0x30, 3); put16(e + 0x32, 1); }
    memcpy(e + 0x200, "\0.shstrtab\0image\0", 17);
    uint8_t *s1 = e + 0x100 + ent, *s2 = e + 0x100 + 2 * ent;
    put32(s1, 1); put32(s2, 11);
    if (is64) { put64(s1 + o_off, 0x200); put64(s1 + o_size, 17); put64(s2 + o_off, 0x300); put64(s2 + o_size, 16); }
    else { put32(s1 + o_off, 0x200); put32(s1 + o_size, 17); put32(s2 + o_off, 0x300); put32(s2 + o_size, 16); }
    out("fuzz_elf", cls, b, sizeof b);
  }
}

#define ROM_LEN 0x3000
static void fwsec(void) {
  static uint8_t rom[ROM_LEN + 12];
  memset(rom, 0, sizeof rom);
  for (int im = 0; im < 2; im++) {
    uint8_t *h = rom + im * 0x800;
    put16(h + TINYNV_OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR, 0x20);
    put16(h + 0x20 + TINYNV_OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN, 0x800 / TINYNV_PCI_ROM_IMAGE_BLOCK_SIZE);
    h[0x20 + TINYNV_OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE] =
        im ? TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_EXT : TINYNV_NV_BCRT_HASH_INFO_BASE_CODE_TYPE_VBIOS_BASE;
  }
  tinynv_bit_header_t bit = {.Signature = 0x00544942u, .HeaderSize = sizeof bit, .TokenSize = sizeof(tinynv_bit_token_t), .TokenEntries = 1};
  memcpy(rom + 0x1b0, &bit, sizeof bit);
  tinynv_bit_token_t tok = {.TokenId = TINYNV_BIT_TOKEN_FALCON_DATA, .DataVersion = 2, .DataSize = 4, .DataPtr = 0x300};
  memcpy(rom + 0x1b0 + sizeof bit, &tok, sizeof tok);
  put32(rom + 0x300, 0x400);
  tinynv_falcon_ucode_table_hdr_t th = {.Version = 1, .HeaderSize = sizeof th, .EntrySize = sizeof(tinynv_falcon_ucode_table_entry_t), .EntryCount = 1};
  memcpy(rom + 0x400, &th, sizeof th);
  tinynv_falcon_ucode_table_entry_t te = {.ApplicationID = TINYNV_FALCON_UCODE_ENTRY_APPID_FWSEC_PROD, .DescPtr = 0x1000};
  memcpy(rom + 0x400 + sizeof th, &te, sizeof te);
  const size_t desc_size = TINYNV_FALCON_UCODE_DESC_V3_SIZE_44 + 2 * 0x180;
  tinynv_falcon_ucode_desc_v3_t d = {.Hdr = {.vDesc = (uint32_t)desc_size << 16}, .StoredSize = 0x400, .IMEMLoadSize = 0x100,
                                     .DMEMLoadSize = 0x100, .PKCDataOffset = 0x180, .UcodeId = 1, .SignatureCount = 2,
                                     .SignatureVersions = 3};
  memcpy(rom + 0x1000, &d, sizeof d);
  uint8_t *img = rom + 0x1000 + desc_size;
  tinynv_falcon_app_if_hdr_t ah = {.version = 1, .headerSize = 4, .entrySize = 8, .entryCount = 1};
  memcpy(img + 0x100, &ah, sizeof ah);
  tinynv_falcon_app_if_entry_t ae = {.id = TINYNV_FALCON_APPLICATION_INTERFACE_ENTRY_ID_DMEMMAPPER, .dmemOffset = 0x40};
  memcpy(img + 0x104, &ae, sizeof ae);
  tinynv_falcon_dmem_mapper_t m = {.cmd_in_buffer_offset = 0x100};
  memcpy(img + 0x140, &m, sizeof m);
  put64(rom + ROM_LEN, 0x7fe00000ull);   // the FRTS offset
  put32(rom + ROM_LEN + 8, 0);           // fuse: version 0, signature 0
  out("fuzz_fwsec", 1, rom, sizeof rom);
  put32(rom + ROM_LEN + 8, 1);           // fuse: version 1, signature 1
  out("fuzz_fwsec", 2, rom, sizeof rom);
}

static void booter(void) {
  static uint8_t b[0x2000];
  memset(b, 0, sizeof b);
  tinynv_nvfw_bin_hdr_t bh = {.header_offset = 0x100, .data_offset = 0x1000, .data_size = 0x1000};
  memcpy(b, &bh, sizeof bh);
  tinynv_nvfw_hs_header_v2_t hs = {.sig_prod_offset = 0x800, .sig_prod_size = 0x80, .patch_loc = 0x180, .patch_sig = 0x184,
                                   .num_sig = 0x188, .header_offset = 0x200};
  memcpy(b + 0x100, &hs, sizeof hs);
  put32(b + 0x180, 0x80); put32(b + 0x184, 0x40); put32(b + 0x188, 2);
  tinynv_nvfw_hs_load_header_v2_t lh = {.os_data_offset = 0x400, .os_data_size = 0x200, .num_apps = 1};
  memcpy(b + 0x200, &lh, sizeof lh);
  tinynv_nvfw_hs_load_header_app_t app = {.offset = 0x100, .size = 0x200};
  memcpy(b + 0x200 + sizeof lh, &app, sizeof app);
  out("fuzz_booter", 1, b, sizeof b);
}

static void bl(void) {
  static uint8_t b[0x800];
  memset(b, 0, sizeof b);
  tinynv_nvfw_bin_hdr_t bh = {.bin_magic = 0x10de, .header_offset = 0x40, .data_offset = 0x200, .data_size = 0x600};
  memcpy(b, &bh, sizeof bh);
  tinynv_riscv_ucode_desc_t d = {.version = 1, .monitorCodeOffset = 0x100, .monitorDataOffset = 0x300};
  memcpy(b + 0x40, &d, sizeof d);
  out("fuzz_bl", 1, b, sizeof b);
}

// status queue snapshots: records built by gspq.c itself, so their checksums are right
#define QSZ 0x10000u
static void put_records(uint8_t *q, uint32_t first_slot, const uint32_t *lens, int n, uint32_t seq0, uint32_t *wp) {
  static uint8_t rec[TINYNV_GSPQ_REC_MAX], payload[TINYNV_GSPQ_REC_MAX];
  tinynv_rpcq_t s;
  memset(&s, 0, sizeof s);
  const uint32_t count = (QSZ - 0x1000) / 0x1000;
  uint32_t slot = first_slot;
  for (int i = 0; i < n; i++) {
    memset(payload, 0x30 + i, lens[i]);
    s.seq = seq0 + (uint32_t)i;
    uint32_t elems = tinynv_gspq_build(&s, 4097 + (uint32_t)i, payload, lens[i], rec);
    for (uint32_t e = 0; e < elems; e++) memcpy(q + 0x1000 + ((slot + e) % count) * 0x1000, rec + e * 0x1000, 0x1000);
    slot = (slot + elems) % count;
  }
  *wp = slot;
}
static void gspq(void) {
  static uint8_t b[5 + QSZ];
  const uint32_t lens1[] = {0, 100, 4020, 9000};
  const uint32_t lens2[] = {9000, 0};
  for (int v = 0; v < 2; v++) {
    memset(b, 0, sizeof b);
    uint8_t *q = b + 5;
    uint32_t wp, start = v ? 13 : 0;
    if (v) put_records(q, start, lens2, 2, 0, &wp);
    else put_records(q, start, lens1, 4, 0, &wp);
    tinynv_msgq_tx_header_t h = {.size = QSZ, .msgSize = 0x1000, .msgCount = (QSZ - 0x1000) / 0x1000, .writePtr = wp,
                                 .flags = 1, .rxHdrOff = 32, .entryOff = 0x1000};
    memcpy(q, &h, sizeof h);
    b[0] = (uint8_t)(v ? 0x02 : 0x00);
    b[1] = (uint8_t)start;
    b[2] = 7;
    put16(b + 3, v ? 5000 : 64);
    out("fuzz_gspq", 1 + v, b, sizeof b);
    b[0] |= 4;   // the racing writer
    out("fuzz_gspq", 3 + v, b, sizeof b);
  }
}

static void seq(void) {
  uint32_t ops[] = {0, 0x1000, 5, 1, 0x1000, 3, 0xff, 2, 0x1000, 1, 1, 0, 0, 3, 50, 4, 0x1000, 2, 5, 6, 7, 8};
  uint8_t b[1 + 40 + sizeof ops];
  memset(b, 0, sizeof b);
  b[0] = 0;
  put32(b + 1, (uint32_t)(10 + sizeof ops / 4));
  put32(b + 5, (uint32_t)(sizeof ops / 4));
  memcpy(b + 41, ops, sizeof ops);
  out("fuzz_seq", 1, b, sizeof b);
  b[0] = 3;   // the third device operation fails
  out("fuzz_seq", 2, b, sizeof b);
}

static void pt(void) {
  const uint8_t a[] = {0, 0, 0, 0, 0x10, 0, 3, 0x33, 0x12, 1, 0, 0, 0, 0xff, 0x0f, 1, 1, 0, 2, 0, 0};
  out("fuzz_pt", 1, a, sizeof a);
}

static void sha(void) {
  out("fuzz_sha", 1, "abc", 3);
  static uint8_t big[1000];
  for (int i = 0; i < 1000; i++) big[i] = (uint8_t)i;
  out("fuzz_sha", 2, big, sizeof big);
  out("fuzz_sha", 3, big, 64);
  out("fuzz_sha", 4, big, 55);
}

// fuzz_image's input is the generator's choices, eight bytes each; any bytes are a cubin. A few lengths, so the first
// inputs differ in how much of the table the fuzzer rather than the seeded generator decides.
static void image(void) {
  static uint8_t b[512];
  for (int i = 0; i < 512; i++) b[i] = (uint8_t)(i * 37 + 11);
  out("fuzz_image", 1, b, 8);
  out("fuzz_image", 2, b, 96);
  out("fuzz_image", 3, b, sizeof b);
}

int main(int argc, char **argv) {
  if (argc != 2) { fprintf(stderr, "usage: seeds DIR\n"); return 2; }
  root = argv[1];
  mkdir(root, 0755);
  elf(); fwsec(); booter(); bl(); gspq(); seq(); pt(); sha(); image();
  return 0;
}
