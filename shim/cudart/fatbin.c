// shim/cudart/fatbin.c - bounded readers of the device code a program embeds: clang's fatbin wrapper, the fatbin
// container, and the ELF images inside it.
// Origin: macuda cuda-shim/libtinycudart/fatbin.c @ 4dfe821. Audit E/F row "libtinycudart/fatbin.c": rewrite (M1).
// Rewrite: every read is checked against a length before it happens.
//   - The 8 MiB fallback scan for "\x7fELF" from an unbounded pointer is gone. Accepted input is clang's wrapper
//     {magic 0x466243b1, version, data, filename} around a fatbin (its header gives the length), a bare fatbin, or a
//     bare ELF (its own header gives the extent). Anything else, and NULL, is "no image".
//   - ELF extents use overflow-checked arithmetic and require ELFCLASS64, little-endian and the standard entry sizes.
//   - the kernel-name reader (icudart_cubin_kernels) is gone: the driver's cubin reader lists them (tinynv.h).
// Fuzzed by shim/test/fuzz_e.c (`make fuzz-e`), the deterministic mutation loop over all three readers.
// The architecture rule is the driver's own, public tinynv_sm_fits (tinynv.h), so the two cannot disagree. The kernel
// names of a cubin come from the driver too (tinynv_module_kernel_name), read by the same reader that loads it.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "icudart.h"

#define WRAPPER_MAGIC 0x466243b1u
#define FATBIN_MAGIC 0xBA55ED50u
#define MAX_IMAGES 16
// No fatbin this library loads comes near this; the bound keeps a corrupt header from naming most of the address space.
#define MAX_FATBIN ((uint64_t)1 << 32)

struct fat_wrapper { int magic; int version; const void *data; void *filename; };

static uint64_t rd64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t rd32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const unsigned char *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// end = off + cnt * ent, or 0 when it overflows
static uint64_t table_end(uint64_t off, uint64_t cnt, uint64_t ent) {
  uint64_t sz, end;
  if (__builtin_mul_overflow(cnt, ent, &sz) || __builtin_add_overflow(off, sz, &end)) return 0;
  return end;
}
// The extent of the ELF at e, or 0 when it is not a 64-bit little-endian ELF that fits in avail bytes. cubins put the
// program headers after the section headers, so the end is whichever table ends later.
static size_t elf_extent(const unsigned char *e, size_t avail) {
  if (avail < 64 || memcmp(e, "\x7f" "ELF", 4) || e[4] != 2 || e[5] != 1) return 0;
  uint16_t phent = rd16(e + 0x36), phnum = rd16(e + 0x38), shent = rd16(e + 0x3a), shnum = rd16(e + 0x3c);
  if ((shnum && shent != 64) || (phnum && phent != 56)) return 0;
  uint64_t sh = shnum ? table_end(rd64(e + 0x28), shnum, shent) : 64, ph = phnum ? table_end(rd64(e + 0x20), phnum, phent) : 64;
  if (!sh || !ph) return 0;
  uint64_t end = sh > ph ? sh : ph;
  return end >= 64 && end <= avail ? (size_t)end : 0;
}
// the same rule as the driver's reader (libicuda/src/exec/cubin.c): ABI version 7 images keep the arch in the low byte
static unsigned elf_sm(const unsigned char *e) { uint32_t f = rd32(e + 0x30); return e[7] == 0x33 ? (f & 0xff) : ((f >> 8) & 0xff); }

int icudart_pick_image(const void *blob, size_t len, unsigned cc, const void **out, size_t *out_len, unsigned *n_out) {
  const unsigned char *b = blob;
  struct { const unsigned char *p; size_t n; unsigned sm; } img[MAX_IMAGES];
  unsigned n = 0;
  if (n_out) *n_out = 0;
  if (!b) return -1;
  if (len >= 16 && rd32(b) == FATBIN_MAGIC) {
    uint64_t hs = rd16(b + 6), fs = rd64(b + 8), lim;
    if (hs < 16 || __builtin_add_overflow(hs, fs, &lim)) return -1;
    if (lim > len) lim = len;
    uint64_t o = hs;
    while (lim >= 16 && o <= lim - 16 && n < MAX_IMAGES) {
      uint64_t ehs = rd32(b + o + 4), sz = rd64(b + o + 8);
      if (ehs < 16 || ehs > lim - o || sz > lim - o - ehs) break;
      size_t x = elf_extent(b + o + ehs, (size_t)sz);   // a compressed or PTX entry is not an ELF and is passed over
      if (x) { img[n].p = b + o + ehs; img[n].n = x; img[n].sm = elf_sm(b + o + ehs); n++; }
      o += ehs + sz;
    }
  } else {
    size_t o = 0, x;
    while (n < MAX_IMAGES && o < len && (x = elf_extent(b + o, len - o))) { img[n].p = b + o; img[n].n = x; img[n].sm = elf_sm(b + o); n++; o += x; }
  }
  if (n_out) *n_out = n;
  if (!n) return -1;
  int best = n == 1 ? 0 : -1;
  for (unsigned i = 0; n > 1 && i < n; i++)
    if (tinynv_sm_fits(img[i].sm, cc) && (best < 0 || img[i].sm > img[best].sm)) best = (int)i;
  if (best < 0) return -2;   // several images and none for this card (or the card is unknown): never guess
  *out = img[best].p; *out_len = img[best].n;
  return 0;
}

int icudart_extract_cubin(const void *fat, unsigned cc, const void **out, size_t *out_len, unsigned *n_out) {
  if (n_out) *n_out = 0;
  if (!fat) return -1;
  const struct fat_wrapper *w = fat;
  const unsigned char *data = (uint32_t)w->magic == WRAPPER_MAGIC ? w->data : fat;
  if (!data) return -1;
  if (rd32(data) == FATBIN_MAGIC) {
    uint64_t hs = rd16(data + 6), fs = rd64(data + 8), total;
    if (hs < 16 || __builtin_add_overflow(hs, fs, &total) || total > MAX_FATBIN) return -1;
    return icudart_pick_image(data, (size_t)total, cc, out, out_len, n_out);
  }
  // a bare ELF: its header bounds it. Reading the 64-byte header is the one read made before a length is known, and it
  // is of the program's own image, which clang emits.
  if (!memcmp(data, "\x7f" "ELF", 4)) {
    size_t x = elf_extent(data, (size_t)MAX_FATBIN);
    if (!x) return -1;
    return icudart_pick_image(data, x, cc, out, out_len, n_out);
  }
  return -1;
}
