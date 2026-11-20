// Written for module D (fuzzing F7): the cubin reader (src/exec/cubin.c, the one bounds-checked ELF reader module C's
// image.c builds on; libicuda/docs/cubin.md). Whatever the bytes, tinynv_cubin_parse either refuses them or returns a
// cubin every one of whose promises holds: each in-file section's bytes lie inside the input (tinynv_cubin_bytes), each
// kernel's code and constant bank 0 lie inside their sections, its parameters inside its bank, and the lookups by name
// find what was parsed. Then what module C's image.c builds on that contract (libicuda/docs/cubin.md): each kernel's
// image with its bytes, relocated, and every defined object symbol looked up by name, whose answer must lie inside the
// image. Built twice by `make fuzz-d`: with fuzz_driver.c (the deterministic gate) and with libFuzzer.
#include "cubin.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

const char fuzz_target_name[] = "fuzz_cubin";
#define MUST(c) do { if (!(c)) { fprintf(stderr, "fuzz_cubin: broken promise: %s (%s:%d)\n", #c, __FILE__, __LINE__); abort(); } } while (0)

// how far the inputs get, said at exit under FUZZ_STATS=1: a harness every input of which is refused at the header
// would pass while testing nothing
static unsigned long n_in, n_parsed, n_imaged, n_globals;
static void stats(void) { fprintf(stderr, "fuzz_cubin: %lu inputs, %lu parsed, %lu images relocated, %lu globals checked\n", n_in, n_parsed, n_imaged, n_globals); }

// FOUND BY THIS HARNESS, MODULE C'S TO FIX (libicuda/docs/cubin.md, "Leaks on refusal"): tinynv_cubin_image's two
// relocation refusals (image.c:201, a symbol index past the table; image.c:238, an undefined symbol other than vprintf
// and __assertfail) return without freeing the laid-out image, its section addresses or the relocations collected so
// far, and neither caller frees them. A guest's cuModuleLoadData of such a cubin leaks up to the 256 MiB layout bound
// per attempt. Inputs that reach either refusal skip the image stage here, so the run stays inside libFuzzer's memory
// limit; the reader's own checks above still run on them. Conservative: any relocation entry that could refuse skips.
//
// ALSO MODULE C'S (verifier, 2026-11-20): place() copies a zero-size PROGBITS section to `bytes + len` while nothing has
// been allocated yet - NULL + 0, undefined behaviour that UBSan stops on (image.c:108; memcpy of 0 bytes, harmless in
// practice). Inputs with an empty PROGBITS section skip the image stage too, until image.c checks for it.
static int image_would_leak(const tinynv_cubin_t *c) {
  for (int i = 0; i < c->nsections; i++) if (c->sections[i].type == 1 && !c->sections[i].size) return 1;
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *r = &c->sections[i];
    if (r->type != 4 && r->type != 9) continue;
    if (r->link >= (uint32_t)c->nsections || c->sections[r->link].type != 2) continue;
    const tinynv_section_t *st = &c->sections[r->link];
    uint64_t ent = r->type == 4 ? 24 : 16, rn = 0, sn = 0, strn = 0;
    const uint8_t *rb = tinynv_cubin_bytes(c, i, &rn), *sb = tinynv_cubin_bytes(c, (int)r->link, &sn);
    const uint8_t *str = st->link < (uint32_t)c->nsections ? tinynv_cubin_bytes(c, (int)st->link, &strn) : NULL;
    if (!rb || !sb) continue;
    for (uint64_t o = 0; o + ent <= rn; o += ent) {
      uint32_t sym = (uint32_t)rb[o + 12] | (uint32_t)rb[o + 13] << 8 | (uint32_t)rb[o + 14] << 16 | (uint32_t)rb[o + 15] << 24;
      if ((uint64_t)sym * 24 + 24 > sn) return 1;
      const uint8_t *sy = sb + (uint64_t)sym * 24;
      uint16_t shndx = (uint16_t)(sy[6] | sy[7] << 8);
      if (shndx && shndx < (uint16_t)c->nsections) continue;
      uint32_t nmo = (uint32_t)sy[0] | (uint32_t)sy[1] << 8 | (uint32_t)sy[2] << 16 | (uint32_t)sy[3] << 24;
      if (!str || nmo >= strn || !memchr(str + nmo, 0, (size_t)(strn - nmo))) return 1;
      const char *nm = (const char *)str + nmo;
      if (strcmp(nm, "vprintf") && strcmp(nm, "__assertfail")) return 1;
    }
  }
  return 0;
}

// Every defined object symbol looked up by name, as a guest's cudaGetSymbolAddress reaches them. tinynv_get_global asks
// BEFORE it builds an image (have_len 0: the lookup runs for what it touches, nothing is asserted), and again with an
// image's length, which every answer must lie inside (M7).
static void walk_globals(const tinynv_cubin_t *c, int have_len, size_t ilen) {
  for (int sct = 0; sct < c->nsections; sct++) {
    const tinynv_section_t *st = &c->sections[sct];
    uint64_t stn = 0, strn = 0;
    const uint8_t *sy0 = st->type == 2 ? tinynv_cubin_bytes(c, sct, &stn) : NULL;
    const uint8_t *str = sy0 && st->link < (uint32_t)c->nsections ? tinynv_cubin_bytes(c, (int)st->link, &strn) : NULL;
    for (uint64_t o = 0; str && o + 24 <= stn; o += 24) {
      const uint8_t *sy = sy0 + o;
      uint32_t nmo = (uint32_t)sy[0] | (uint32_t)sy[1] << 8 | (uint32_t)sy[2] << 16 | (uint32_t)sy[3] << 24;
      uint16_t shndx = (uint16_t)(sy[6] | sy[7] << 8);
      if ((sy[4] & 0xf) != 1 || !shndx || shndx >= c->nsections || nmo >= strn) continue;
      const char *nm = (const char *)str + nmo;
      if (!memchr(nm, 0, (size_t)(strn - nmo))) continue;
      uint64_t off = 0, sz = 0;
      if (tinynv_cubin_global(c, nm, &off, &sz)) continue;
      if (!have_len) continue;
      MUST(off <= ilen && sz <= ilen - off);   // M7: a global handed out lies inside the module
      n_globals++;
    }
  }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (!n_in++ && getenv("FUZZ_STATS")) atexit(stats);
  tinynv_cubin_t c;
  memset(&c, 0, sizeof c);
  if (tinynv_cubin_parse(data, size, &c)) return 0;
  n_parsed++;
  for (int i = 0; i < c.nsections; i++) {
    uint64_t n = 0;
    const uint8_t *b = tinynv_cubin_bytes(&c, i, &n);
    if (b) {
      MUST(b >= data && n <= size && (size_t)(b - data) <= size - n);
      volatile uint8_t sink = 0;
      for (uint64_t j = 0; j < n; j += 997) sink ^= b[j];   // touched, so a wrong span is ASan's to see
      if (n) sink ^= b[n - 1];
      (void)sink;
    }
  }
  for (int k = 0; k < c.nkernels; k++) {
    const tinynv_kernel_desc_t *d = &c.kernels[k];
    MUST(d->name != NULL);
    MUST(tinynv_cubin_kernel(&c, d->name) == d);   // names are unique (L4) and the index finds each
    for (int p = 0; p < d->nparams && p < TINYNV_MAX_PARAMS; p++)
      MUST((uint64_t)d->params[p].offset + d->params[p].size <= d->param_size);
    if (d->nparams) MUST((uint64_t)d->param_base + d->param_size <= d->const0_size);   // M4: the parameters fit bank 0
    (void)tinynv_kernel_thread_limit(d);
  }
  MUST(tinynv_cubin_kernel(&c, "") == NULL || c.nkernels);
  // The reader bounds a layout at TINYNV_CUBIN_IMAGE_MAX (256 MiB), and a 13 KB input can declare that much NOBITS
  // memory, which is legitimate (__device__ arrays) and costs that much host memory under ASan per input. The image
  // stage is run for layouts under 32 MiB, so libFuzzer stays inside its memory limit; parsing covers the rest.
  uint64_t span = 0, top = 0;   // the reader's own layout bound: max(addr + size) plus every section placed after it
  for (int i = 0; i < c.nsections; i++) {
    const tinynv_section_t *x = &c.sections[i];
    uint64_t sz = x->size < (1ull << 40) ? x->size : (1ull << 40), ad = x->addr < (1ull << 40) ? x->addr : (1ull << 40);
    span += sz + (x->align < 4096 ? x->align : 4096) + 128;
    if (ad + sz > top) top = ad + sz;
  }
  span += top;
  walk_globals(&c, 0, 0);
  if (image_would_leak(&c)) span = UINT64_MAX;
  for (int k = 0; span < (32ull << 20) && k < c.nkernels && k < 4; k++) {
    tinynv_image_t im;
    if (tinynv_cubin_image(&c, c.kernels[k].name, 1, &im)) continue;
    int rc = tinynv_image_relocate(&im, 0x7f0000000000ull);
    size_t ilen = im.len;
    tinynv_image_free(&im);
    if (rc) continue;
    n_imaged++;
    walk_globals(&c, 1, ilen);
  }
  tinynv_cubin_free(&c);
  return 0;
}
