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
  for (int k = 0; k < c.nkernels && k < 4; k++) {
    tinynv_image_t im;
    if (tinynv_cubin_image(&c, c.kernels[k].name, 1, &im)) continue;
    int rc = tinynv_image_relocate(&im, 0x7f0000000000ull);
    size_t ilen = im.len;
    tinynv_image_free(&im);
    if (rc) continue;
    n_imaged++;
    for (int sct = 0; sct < c.nsections; sct++) {   // the symbol tables, as a guest's cudaGetSymbolAddress reaches them
      const tinynv_section_t *st = &c.sections[sct];
      uint64_t stn = 0, strn = 0;
      const uint8_t *sy0 = st->type == 2 ? tinynv_cubin_bytes(&c, sct, &stn) : NULL;
      const uint8_t *str = sy0 && st->link < (uint32_t)c.nsections ? tinynv_cubin_bytes(&c, (int)st->link, &strn) : NULL;
      for (uint64_t o = 0; str && o + 24 <= stn; o += 24) {
        const uint8_t *sy = sy0 + o;
        uint32_t nmo = (uint32_t)sy[0] | (uint32_t)sy[1] << 8 | (uint32_t)sy[2] << 16 | (uint32_t)sy[3] << 24;
        uint16_t shndx = (uint16_t)(sy[6] | sy[7] << 8);
        if ((sy[4] & 0xf) != 1 || !shndx || shndx >= c.nsections || nmo >= strn) continue;
        const char *nm = (const char *)str + nmo;
        if (!memchr(nm, 0, (size_t)(strn - nmo))) continue;
        uint64_t off = 0, sz = 0;
        if (tinynv_cubin_global(&c, nm, &off, &sz)) continue;
        MUST(off <= ilen && sz <= ilen - off);   // M7: a global handed out lies inside the module
        n_globals++;
      }
    }
  }
  tinynv_cubin_free(&c);
  return 0;
}
