// F1 (docs/audit/C-bringup.md, fuzz plan): the VBIOS FWSEC parse on ROM bytes. The last 4 bytes are the rollback fuse,
// the 8 before them the FRTS offset; the rest is the ROM. Invariants: on success the image holds IMEM + DMEM (M5), and
// every patch stayed inside it (ASan, on a heap image of exactly image_len bytes).
#include "vbios.h"
#include "tinynv_internal.h"
#include "fuzz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint32_t fuse_val;
static uint32_t fuse(void *ctx, uint32_t reg) { (void)ctx; (void)reg; return fuse_val; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 12 || size > (1u << 20) + 12) return 0;
  size_t rom_len = size - 12;
  uint64_t frts;
  memcpy(&frts, data + rom_len, 8);
  memcpy(&fuse_val, data + rom_len + 8, 4);
  uint8_t *rom = malloc(rom_len ? rom_len : 1);
  if (!rom) return 0;
  memcpy(rom, data, rom_len);
  tinynv_fwsec_parsed_t p;
  if (!tinynv_vbios_fwsec_parse(rom, rom_len, frts, fuse, NULL, &p)) {
    FUZZ_CHECK(!(!p.image || (uint64_t)p.desc.IMEMLoadSize + p.desc.DMEMLoadSize > p.image_len));
    tinynv_vbios_fwsec_parsed_free(&p);
  }
  free(rom);
  return 0;
}
