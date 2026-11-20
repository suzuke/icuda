// Written for module C (docs/audit/C-bringup.md H3, L13): the loadable-image layout and relocations, against a cubin
// whose section headers lie.
//
// tinynv_cubin_image, tinynv_image_relocate and tinynv_cubin_global take every section's address, offset, size and
// alignment, and every relocation's offset, from the file. Each case below is a section table that a parser could hand
// over (cubin.c is module D's and is being rewritten; image.c must not depend on what it checks) and that the old code
// turned into a write outside the image, a read outside the file, or a loop that never ends:
//   - place: a declared address near 2^64, so address + size wraps and the copy lands before the block (audit probe);
//   - grow: a declared address past 2^63, so the capacity doubling wraps to 0 and never ends (audit probe, a hang);
//   - reloc: a relocation at 2^64 - 4, so at + 8 wraps and the bound check passes (audit probe);
//   - a section whose bytes are not in the file, a relocation table and a string table likewise;
//   - a relocation whose offset is past the image, refused when the image is built rather than when it is used;
//   - a global whose value + size wraps; an alignment that is not a power of two.
// Each case has its own alarm, so a hang is a failure of that case and not of the run. One control: a well-formed
// two-section image with one relocation is built and relocated, and the relocated word is checked.
#include "cubin.h"
#include "tinynv_internal.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LIVE_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define LIVE_ASAN 1
#endif
#ifdef LIVE_ASAN
#include <sanitizer/allocator_interface.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static const char *current;
static void on_alarm(int sig) {
  (void)sig;
  char line[160];
  int n = snprintf(line, sizeof line, "  FAIL: %s: still running after 5 s (a hang)\n", current);
  if (n > 0) (void)!write(1, line, (size_t)n);
  _exit(1);
}
static void begin(const char *name) { current = name; alarm(5); }
static void end(void) { alarm(0); }

#define PROGBITS 1
#define SYMTAB 2
#define STRTAB 3
#define RELA 4
#define NOBITS 8

static uint8_t file[0x4000];

static int image(tinynv_section_t *s, int n, const char *kernel, tinynv_image_t *im) {
  tinynv_cubin_t c = {.img = file, .len = sizeof file, .nsections = n, .sections = s};
  return tinynv_cubin_image(&c, kernel, 1, im);
}

// 0. control: .text.k at 0 (0x100 bytes), .nv.global.init appended, one R_CUDA_64 in .text.k pointing at the global
static void control(void) {
  begin("control");
  memset(file, 0, sizeof file);
  // symtab at 0x1000: symbol 0 null, symbol 1 an object in section 2 at value 8
  uint8_t *sy = file + 0x1000 + 24;
  sy[4] = 1; sy[6] = 2; sy[8] = 8;
  // rela at 0x2000: r_offset 0x10, info (sym 1, type 2), addend 4
  uint64_t rel[3] = {0x10, (1ull << 32) | 2, 4};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[5] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".nv.global.init", .type = PROGBITS, .off = 0x200, .size = 0x40},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48, .link = 0},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x2000, .size = 24, .link = 3},
  };
  tinynv_image_t im;
  int rc = image(s, 5, "k", &im);
  CHECK(rc == 0, "control: built: %s", rc ? tinynv_last_error() : "");
  if (!rc) {
    CHECK(im.len == 0x140 && im.text_off == 0, "control: .text.k at 0 and the global appended at 0x100 (length %zu)", im.len);
    CHECK(im.nrelocs == 1, "control: one relocation (%d)", im.nrelocs);
    rc = tinynv_image_relocate(&im, 0x100000);
    uint64_t v = 0;
    if (!rc) memcpy(&v, im.bytes + im.text_off + 0x10, 8);
    CHECK(rc == 0 && im.nrelocs == 1 && v == 0x100000 + im.relocs[0].target + 4, "control: relocated word %#llx: %s",
          (unsigned long long)v, rc ? tinynv_last_error() : "");
    tinynv_image_free(&im);
  }
  end();
}

// 1. the audit's probe: a declared address near 2^64
static void place_wrap(void) {
  begin("place_wrap");
  tinynv_section_t s[2] = {{.sname = ".text.k", .type = PROGBITS, .addr = 0, .off = 0, .size = 0x100},
                           {.sname = ".nv.global.init", .type = PROGBITS, .addr = 0xfffffffffffff000ull, .off = 0, .size = 0x2000}};
  tinynv_image_t im;
  int rc = image(s, 2, "k", &im);
  CHECK(rc != 0, "place_wrap: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 2. the audit's probe: a declared address past 2^63 (the capacity doubling wrapped to 0 and spun)
static void grow_hang(void) {
  begin("grow_hang");
  tinynv_section_t s[1] = {{.sname = ".text.k", .type = PROGBITS, .addr = 0x8000000000000000ull, .off = 0, .size = 0x10}};
  tinynv_image_t im;
  int rc = image(s, 1, "k", &im);
  CHECK(rc != 0, "grow_hang: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 3. the audit's probe: a relocation at 2^64 - 4
static void reloc_wrap(void) {
  begin("reloc_wrap");
  tinynv_image_t im;
  memset(&im, 0, sizeof im);
  im.bytes = calloc(1, 64);
  im.len = 64;
  tinynv_reloc_t r = {.at = 0xfffffffffffffffcull, .target = 0, .type = 2, .addend = 0};
  im.relocs = &r;
  im.nrelocs = 1;
  int rc = tinynv_image_relocate(&im, 0x1000);
  CHECK(rc != 0, "reloc_wrap: refused");
  free(im.bytes);
  end();
}

// 4. a code section whose bytes are past the end of the file
static void section_outside_file(void) {
  begin("section_outside_file");
  tinynv_section_t s[1] = {{.sname = ".text.k", .type = PROGBITS, .off = sizeof file - 0x10, .size = 0x1000}};
  tinynv_image_t im;
  int rc = image(s, 1, "k", &im);
  CHECK(rc != 0, "section_outside_file: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 5. a relocation table whose offset is past the file (the old loop trusted s->off + s->size)
static void rela_outside_file(void) {
  begin("rela_outside_file");
  memset(file, 0, sizeof file);
  tinynv_section_t s[4] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x100000, .size = 24, .link = 2},
  };
  tinynv_image_t im;
  int rc = image(s, 4, "k", &im);
  CHECK(rc != 0, "rela_outside_file: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 6. a symbol table past the file
static void symtab_outside_file(void) {
  begin("symtab_outside_file");
  memset(file, 0, sizeof file);
  uint64_t rel[3] = {0x10, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[4] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x100000, .size = 48},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x2000, .size = 24, .link = 2},
  };
  tinynv_image_t im;
  int rc = image(s, 4, "k", &im);
  CHECK(rc != 0, "symtab_outside_file: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 7. a relocation whose offset is past the image: refused when the image is built, not later
static void reloc_past_image(void) {
  begin("reloc_past_image");
  memset(file, 0, sizeof file);
  uint8_t *sy = file + 0x1000 + 24;
  sy[4] = 1; sy[6] = 1;
  uint64_t rel[3] = {0xfffffffffffffff0ull, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[4] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x2000, .size = 24, .link = 2},
  };
  tinynv_image_t im;
  int rc = image(s, 4, "k", &im);
  CHECK(rc != 0, "reloc_past_image: refused at build");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 8. a string table past the file, reached through an undefined symbol's name
static void strtab_outside_file(void) {
  begin("strtab_outside_file");
  memset(file, 0, sizeof file);
  uint8_t *sy = file + 0x1000 + 24;   // symbol 1: undefined (shndx 0), name at 1
  sy[0] = 1;
  uint64_t rel[3] = {0x10, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[5] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48, .link = 4},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x2000, .size = 24, .link = 2},
    {.sname = ".strtab", .type = STRTAB, .off = 0x7ffffffffff00000ull, .size = 0x100000},
  };
  tinynv_image_t im;
  int rc = image(s, 5, "k", &im);
  CHECK(rc != 0, "strtab_outside_file: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 9. a global whose value + size wraps past its section's size check
static void global_wrap(void) {
  begin("global_wrap");
  memset(file, 0, sizeof file);
  memcpy(file + 0x3000, "\0g\0", 3);
  uint8_t *sy = file + 0x1000 + 24;
  sy[0] = 1; sy[4] = 1; sy[6] = 1;
  uint64_t value = 0x10, size = 0xfffffffffffffff8ull;
  memcpy(sy + 8, &value, 8);
  memcpy(sy + 16, &size, 8);
  tinynv_section_t s[4] = {
    {.sname = "", .type = 0},
    {.sname = ".nv.global.init", .type = PROGBITS, .off = 0x100, .size = 0x40},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48, .link = 3},
    {.sname = ".strtab", .type = STRTAB, .off = 0x3000, .size = 3},
  };
  tinynv_cubin_t c = {.img = file, .len = sizeof file, .nsections = 4, .sections = s};
  uint64_t off = 0, sz = 0;
  int rc = tinynv_cubin_global(&c, "g", &off, &sz);
  CHECK(rc != 0, "global_wrap: refused (got offset %#llx size %#llx)", (unsigned long long)off, (unsigned long long)sz);
  end();
}

// 10. an alignment that is not a power of two, and one so large the padding wraps
static void bad_align(void) {
  begin("bad_align");
  tinynv_section_t s[2] = {{.sname = ".text.k", .type = PROGBITS, .off = 0, .size = 0x10},
                           {.sname = ".nv.constant0.k", .type = PROGBITS, .off = 0, .size = 0x10, .align = 0x8000000000000001ull}};
  tinynv_image_t im;
  int rc = image(s, 2, "k", &im);
  CHECK(rc != 0, "bad_align: refused");
  if (!rc) tinynv_image_free(&im);
  end();
}

// 12. A RELOCATION AGAINST A SECTION THAT IS NOT LOADED (libicuda/docs/cubin.md, module D's recommendation 2). Only
// PROGBITS and NOBITS sections are placed in the block; any other section keeps its declared address, which is 0 in a
// cubin, so a relocation of, say, `.nv.info.k` patched the first bytes of the image - inside `.text.k` here. It is
// skipped, as the oracle skips `.eh_frame`: nothing of that section is uploaded, so there is nothing to patch.
static void reloc_target_not_loaded(void) {
  begin("reloc_target_not_loaded");
  memset(file, 0, sizeof file);
  for (int i = 0; i < 0x100; i++) file[0x100 + i] = (uint8_t)i;
  uint8_t *sy = file + 0x1000 + 24;
  sy[4] = 1; sy[6] = 1;   // symbol 1: an object in .text.k
  uint64_t rel[3] = {0, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[5] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48},
    {.sname = ".nv.info.k", .type = 0x70000000, .off = 0x300, .size = 0x40},
    {.sname = ".rela.nv.info.k", .type = RELA, .off = 0x2000, .size = 24, .link = 2},
  };
  tinynv_image_t im;
  int rc = image(s, 5, "k", &im);
  CHECK(rc == 0, "reloc_target_not_loaded: built: %s", rc ? tinynv_last_error() : "");
  if (!rc) {
    CHECK(im.nrelocs == 0, "reloc_target_not_loaded: no relocation kept (%d, the first at %#llx)", im.nrelocs,
          im.nrelocs ? (unsigned long long)im.relocs[0].at : 0ull);
    rc = tinynv_image_relocate(&im, 0x100000);
    int same = !rc && im.len >= 0x100 && !memcmp(im.bytes, file + 0x100, 0x100);
    CHECK(same, "reloc_target_not_loaded: .text.k unchanged after relocation");
    tinynv_image_free(&im);
  }
  end();
}

// 13. A RELOCATION SECTION CALLED JUST ".rela" (module D's verifier, on vecadd.sm90.cubin: `.rela.debug_frame` renamed,
// r_offset 2^64 - 8, R_CUDA_64). Its target name is "", which is the null section's name, so the target was section 0.
// The base image.c then wrote 8 bytes before the block. A target is never section 0, whatever its header says (here
// it claims to be PROGBITS, so it is placed), and a relocation writes only inside the section it names.
static void reloc_null_target(void) {
  begin("reloc_null_target");
  memset(file, 0, sizeof file);
  for (int i = 0; i < 0x100; i++) file[0x100 + i] = (uint8_t)i;
  uint8_t *sy = file + 0x1000 + 24;
  sy[4] = 1; sy[6] = 1;
  uint64_t rel[6] = {0x20, (1ull << 32) | 2, 0, 0xfffffffffffffff8ull, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  for (int kind = 0; kind < 2; kind++) {   // kind 0: inside the block, past section 0; kind 1: D's r_offset
    tinynv_section_t s[4] = {
      {.sname = "", .type = PROGBITS, .off = 0x400, .size = 0x10},
      {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
      {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48},
      {.sname = ".rela", .type = RELA, .off = 0x2000 + 24 * kind, .size = 24, .link = 2},
    };
    tinynv_image_t im;
    int rc = image(s, 4, "k", &im);
    if (rc) { CHECK(1, "refused"); continue; }   // refusing is also safe
    CHECK(im.nrelocs == 0, "reloc_null_target %d: no relocation kept against section 0 (%d, at %#llx)", kind,
          im.nrelocs, im.nrelocs ? (unsigned long long)im.relocs[0].at : 0ull);
    size_t t = im.text_off;
    rc = tinynv_image_relocate(&im, 0x100000);
    CHECK(!rc && t + 0x100 <= im.len && !memcmp(im.bytes + t, file + 0x100, 0x100),
          "reloc_null_target %d: .text.k unchanged", kind);
    tinynv_image_free(&im);
  }
  end();
}

// 14. A RELOCATION WRITES INSIDE ITS OWN SECTION, not merely inside the block: one at the end of .text.k (r_offset
// 0x100 of a 0x100 byte section) landed on the first bytes of the next section, .nv.global.init.
static void reloc_past_its_section(void) {
  begin("reloc_past_its_section");
  memset(file, 0, sizeof file);
  uint8_t *sy = file + 0x1000 + 24;
  sy[4] = 1; sy[6] = 2;
  uint64_t rel[3] = {0x100, (1ull << 32) | 2, 0};
  memcpy(file + 0x2000, rel, sizeof rel);
  tinynv_section_t s[5] = {
    {.sname = "", .type = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100},
    {.sname = ".nv.global.init", .type = PROGBITS, .off = 0x200, .size = 0x40},
    {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 48},
    {.sname = ".rela.text.k", .type = RELA, .off = 0x2000, .size = 24, .link = 3},
  };
  tinynv_image_t im;
  int rc = image(s, 5, "k", &im);
  CHECK(rc != 0, "reloc_past_its_section: refused (at %#llx in a %zu byte image)",
        rc ? 0ull : (unsigned long long)(im.nrelocs ? im.relocs[0].at : 0), rc ? (size_t)0 : im.len);
  if (!rc) tinynv_image_free(&im);
  end();
}

// 15. AN EMPTY FIRST PROGBITS SECTION (module D's verifier): the block is still NULL when it is placed, and the base
// image.c formed NULL + 0 for its copy, which UBSan reports (pointer-overflow). Seen only in the sanitizer build.
static void empty_first_progbits(void) {
  begin("empty_first_progbits");
  memset(file, 0, sizeof file);
  tinynv_section_t s[3] = {
    {.sname = "", .type = 0},
    {.sname = ".nv.constant0.k", .type = PROGBITS, .off = 0x100, .size = 0},
    {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x80},
  };
  tinynv_image_t im;
  int rc = image(s, 3, "k", &im);
  CHECK(rc == 0 && im.len == 0x80, "empty_first_progbits: built (%s)", rc ? tinynv_last_error() : "");
  if (!rc) tinynv_image_free(&im);
  tinynv_section_t only[2] = {{.sname = "", .type = 0}, {.sname = ".text.k", .type = PROGBITS, .off = 0x100}};
  rc = image(only, 2, "k", &im);
  CHECK(rc == 0 && im.len == 0, "empty_first_progbits: an empty kernel alone (%s)", rc ? tinynv_last_error() : "");
  if (!rc) { CHECK(tinynv_image_relocate(&im, 0x100000) == 0, "empty_first_progbits: relocated"); tinynv_image_free(&im); }
  end();
}

// 11. REPEATED REFUSED LOADS DO NOT GROW THE HEAP (audit L13; module D's fuzz_cubin found it as a leak of up to the
// 256 MiB layout bound per cuModuleLoadData). Every refusal in the relocation loop used to return with the laid-out
// block, the section addresses and the relocations collected so far still allocated, and neither caller can free the
// block, which is still local then. Each kind of refusal reached after the block exists is repeated 500 times on a
// 64 KiB layout (a declared address of 0x10000); the bytes the allocator holds must not grow by more than 1 MiB,
// where the leak grows them by at least 32 MiB per kind.
static size_t live_bytes(void) {
#ifdef LIVE_ASAN
  return __sanitizer_get_current_allocated_bytes();
#elif defined(__APPLE__)
  malloc_statistics_t st;
  malloc_zone_statistics(NULL, &st);
  return st.size_in_use;
#else
  return 0;   // not measured on this platform: the case still runs every refusal
#endif
}

static void refused_load_leak(void) {
  begin("refused_load_leak");
  alarm(30);
  // kind 0: a symbol index past the table (old image.c:201); kind 1: an undefined symbol other than vprintf and
  // __assertfail (old :238); kind 2: a relocation past the image; kind 3: a relocation table past the file
  static const char *kinds[] = {"symbol past the table", "unresolvable undefined symbol", "relocation past the image",
                                "relocation table past the file"};
  for (int kind = 0; kind < 4; kind++) {
    memset(file, 0, sizeof file);
    uint8_t *sy = file + 0x1000 + 24;   // symbol 1: undefined, named "foo" at strtab offset 1
    sy[0] = 1;
    sy[24 + 4] = 1; sy[24 + 6] = 5;     // symbol 2: an object in .nv.global.init
    memcpy(file + 0x3000, "\0foo", 5);
    // two relocations: the first one valid against symbol 2 (so out->relocs is allocated), the second the refusal
    uint64_t rel[6] = {0x10, (2ull << 32) | 2, 0, kind == 2 ? 0x100000ull : 0x18, ((kind == 0 ? 7ull : 1ull) << 32) | 2, 0};
    memcpy(file + 0x2000, rel, sizeof rel);
    tinynv_section_t s[6] = {
      {.sname = "", .type = 0},
      {.sname = ".text.k", .type = PROGBITS, .off = 0x100, .size = 0x100, .addr = 0x10000},
      {.sname = ".symtab", .type = SYMTAB, .off = 0x1000, .size = 72, .link = 4},
      {.sname = ".rela.text.k", .type = RELA, .off = kind == 3 ? 0x100000 : 0x2000, .size = 48, .link = 2},
      {.sname = ".strtab", .type = STRTAB, .off = 0x3000, .size = 0x10},
      {.sname = ".nv.global.init", .type = PROGBITS, .off = 0x200, .size = 0x40},
    };
    tinynv_image_t im;
    int rc = image(s, 6, "k", &im);   // once outside the measurement, for whatever is allocated on first use
    CHECK(rc != 0, "refused_load_leak: %s refused", kinds[kind]);
    if (!rc) { tinynv_image_free(&im); continue; }
    CHECK(im.bytes == NULL && im.relocs == NULL && im.nrelocs == 0, "refused_load_leak: %s leaves the image empty",
          kinds[kind]);
    size_t before = live_bytes();
    int refused = 0;
    for (int i = 0; i < 500; i++) refused += image(s, 6, "k", &im) != 0;
    size_t after = live_bytes();
    CHECK(refused == 500, "refused_load_leak: %s refused every time (%d of 500)", kinds[kind], refused);
    CHECK(after <= before + (1u << 20), "refused_load_leak: %s: heap grew by %zu bytes over 500 refused loads",
          kinds[kind], after > before ? after - before : 0);
  }
  end();
}

static const struct { const char *name; void (*run)(void); } cases[] = {
  {"control", control}, {"place_wrap", place_wrap}, {"grow_hang", grow_hang}, {"reloc_wrap", reloc_wrap},
  {"section_outside_file", section_outside_file}, {"rela_outside_file", rela_outside_file},
  {"symtab_outside_file", symtab_outside_file}, {"reloc_past_image", reloc_past_image},
  {"strtab_outside_file", strtab_outside_file}, {"global_wrap", global_wrap}, {"bad_align", bad_align},
  {"refused_load_leak", refused_load_leak}, {"reloc_target_not_loaded", reloc_target_not_loaded},
  {"reloc_null_target", reloc_null_target}, {"reloc_past_its_section", reloc_past_its_section},
  {"empty_first_progbits", empty_first_progbits},
};

// with an argument, that case alone (so a case that crashes the unfixed code does not hide the ones after it)
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);   // a hang ends in _exit: nothing may be left in a buffer
  signal(SIGALRM, on_alarm);
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    if (argc < 2 || !strcmp(argv[1], cases[i].name)) cases[i].run();
  printf(fails ? "image bounds: %d of %d checks failed\n" : "image bounds: all %d checks passed\n", fails ? fails : checks, checks);
  return fails || !checks ? 1 : 0;
}
