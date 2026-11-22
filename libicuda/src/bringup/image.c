// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/image.c.
// Audit: docs/audit/C-bringup.md H3 and docs/audit/D-execution.md H1 (image.c: fix / rewrite with cubin.c).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// Turning a cubin into the block that goes into device memory.
//
// A cubin is not a loadable thing. The kernel's code, each constant bank and any __device__ data are separate ELF
// sections, and the addresses the GPU is handed - the program address in the descriptor, each constant buffer's address -
// are offsets into one contiguous block that has to be built first. Sections that declare an address are placed at it;
// the rest are appended in the order they appear, aligned, and told where they landed.
//
// Then the relocations. A cubin's code needs none - every kernel this driver has looked at has an empty .rela.text - but
// its constant banks do: a kernel using a __device__ lookup table reads the table's address out of a constant bank, and
// that address is only known once the block has one. Every quantised llama.cpp kernel of the IQ family works this way,
// eleven pointers each into a 26 KB table. Skipping this stage does not fail to load; it launches a kernel that reads a
// table at address zero.
//
// The layout must match the python oracle's exactly, because the numbers in the kernel descriptor are offsets into it
// and the descriptor is compared against the oracle's byte for byte. test_image checks that against the oracle's own
// elf_loader on the same cubins.
#include "cubin.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define SHT_RELA 4
#define SHT_REL 9
#define SHT_NOBITS 8
#define CUDA_SECTION_ALIGN 128 // what the oracle loads cubins with, and a section may ask for more
// Bounds on what a section table may ask for (audit C-H3). Every address, offset, size, alignment and relocation offset
// below comes from the file, so each is checked before it is added or used: a block of at most the reader's
// TINYNV_CUBIN_IMAGE_MAX (256 MiB; it was this file's own 1 GB before module D's reader defined one bound for both), an
// alignment that is zero or a power of two of at most 1 MB, a section's bytes inside the file, a relocation's 8 bytes
// inside the block. cubin.c (module D) parses the headers and promises most of this (cubin.h, the reader's contract);
// this file reads section bytes only through the reader's accessor and still does not rely on what it checks:
// test_image_bounds and fuzz_image hand it section tables no parser has seen.
#define IMAGE_MAX TINYNV_CUBIN_IMAGE_MAX
#define ALIGN_MAX (1ull << 20)

// the CUDA relocation types that appear in a cubin, and what each one writes
#define R_CUDA_64 2         // the whole address, eight bytes
#define R_CUDA_32_LO 0x38   // its low half, four bytes, four bytes into the record's target
#define R_CUDA_32_HI 0x39   // its high half, likewise

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

// a section's bytes are inside the file
static int in_file(const tinynv_cubin_t *c, const tinynv_section_t *s) {
  return c->img && s->off <= c->len && s->size <= c->len - s->off;
}

// A section's bytes, through the reader's accessor (module D, tinynv_cubin_bytes) and only when this file's own bound
// holds as well: the accessor refuses a NOBITS section and an index out of range, and trusts the parse for the rest.
// NULL when either refuses, or when they disagree about the size. `s` is one of c->sections.
static const uint8_t *sec_bytes(const tinynv_cubin_t *c, const tinynv_section_t *s) {
  if (!in_file(c, s)) return NULL;
  uint64_t n = 0;
  const uint8_t *p = tinynv_cubin_bytes(c, (int)(s - c->sections), &n);
  return p && n == s->size ? p : NULL;
}

// The name of the symbol a relocation names, from the string table its symbol table points at.
static const char *strtab_name(const tinynv_cubin_t *c, const tinynv_section_t *symtab, const uint8_t *sym) {
  if (c->nsections <= 0 || symtab->link >= (uint32_t)c->nsections) return NULL;
  const tinynv_section_t *str = &c->sections[symtab->link];
  const uint8_t *tab = sec_bytes(c, str);
  if (!tab) return NULL;
  uint32_t at = rd32(sym);
  if (at >= str->size) return NULL;
  const char *n = (const char *)tab + at;
  return memchr(n, 0, (size_t)(str->size - at)) ? n : NULL;   // must be terminated inside the table
}

// A section that has bytes in the loadable block: PROGBITS, or NOBITS with a size (an empty NOBITS section is given no
// place). Nothing else may be a relocation's target or a symbol's home: it keeps its declared address, which is 0 in a
// cubin, and so would resolve to the start of the image.
static int placed(const tinynv_section_t *s) {
  return s->type == SHT_PROGBITS || (s->type == SHT_NOBITS && s->size);
}

typedef struct { uint64_t lo, hi; int i; } span_t;
static int span_cmp(const void *a, const void *b) {
  const span_t *x = a, *y = b;
  return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static const char *after_prefix(const char *s, const char *prefix) {
  size_t n = strlen(prefix);
  return strncmp(s, prefix, n) ? NULL : s + n;
}

// ".nv.constant<N>" or ".nv.constant<N>.<kernel>": the bank number; -1 if this is not a constant bank, -2 if it is
// spelled as one and is not a decimal number without leading zeros (".nv.constant03" would bind bank 3 beside a
// ".nv.constant3" - the second fresh verifier - so it is refused rather than read either way).
static int constbank_of(const char *name, const char **rest) {
  const char *p = after_prefix(name, ".nv.constant");
  if (!p || *p < '0' || *p > '9') return -1;
  if (p[0] == '0' && p[1] >= '0' && p[1] <= '9') return -2;
  int n = 0, digits = 0;
  while (*p >= '0' && *p <= '9') {
    if (++digits > 6) return -2;   // no bank number is this long; and n * 10 must not overflow
    n = n * 10 + (*p++ - '0');
  }
  if (*p && *p != '.') return -2;
  *rest = p;
  return n;
}

static int grow(uint8_t **buf, size_t *len, size_t *cap, size_t want) {
  if (want <= *cap) return 0;
  if (want > IMAGE_MAX) return tinynv_fail("cubin: a %zu byte image is past the %llu MB bound", want, IMAGE_MAX >> 20);
  size_t cap2 = *cap ? *cap : 4096;
  while (cap2 < want) cap2 *= 2;
  uint8_t *p = realloc(*buf, cap2);
  if (!p) return tinynv_fail("out of memory for a %zu byte image", cap2);
  // Everything past the old CAPACITY is new and zeroed. It used to start at *len, and the first call is given the whole
  // declared length as *len, so the gaps below declared addresses and declared NOBITS data went to the device as
  // whatever the heap held (verifier, img1 E; test_image_bounds gaps_are_zero). Below the old capacity every byte was
  // either zeroed here before or copied from a section.
  (void)len;
  memset(p + *cap, 0, cap2 - *cap);
  *buf = p;
  *cap = cap2;
  return 0;
}

// Where every section goes in the loadable block: its declared address if it has one, else appended in file order at
// CUDA's 128-byte alignment (or the section's own, if larger). Only SHT_PROGBITS sections are placed. Shared by
// tinynv_cubin_image and tinynv_cubin_global, so a global's address is computed from THE layout the image is built with
// and not from a second copy of it that could drift. On failure nothing is allocated and *bytes is NULL.
static int place(const tinynv_cubin_t *c, uint64_t *addr, int with_bytes, uint8_t **bytes_out, size_t *len_out,
                 size_t *cap_out) {
  for (int i = 0; i < c->nsections; i++) addr[i] = c->sections[i].addr;

  // Sections that declare an address fix the block's size before anything is appended.
  size_t len = 0, cap = 0;
  uint8_t *bytes = NULL;
  *bytes_out = NULL;
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_PROGBITS && s->type != SHT_NOBITS) continue;
    if (s->align > ALIGN_MAX || (s->align & (s->align - 1)))
      return tinynv_fail("cubin: section %s asks for an alignment of %#llx", s->sname, (unsigned long long)s->align);
    if (s->type == SHT_PROGBITS && !in_file(c, s))
      return tinynv_fail("cubin: section %s's %llu bytes at %#llx are not in the %zu byte file", s->sname,
                         (unsigned long long)s->size, (unsigned long long)s->off, c->len);
    if (addr[i] > IMAGE_MAX || s->size > IMAGE_MAX - addr[i])
      return tinynv_fail("cubin: section %s at %#llx (%llu bytes) is past the %llu MB image bound", s->sname,
                         (unsigned long long)addr[i], (unsigned long long)s->size, IMAGE_MAX >> 20);
    if (s->type == SHT_PROGBITS && addr[i] && addr[i] + s->size > len) len = (size_t)(addr[i] + s->size);
  }
  if (with_bytes && grow(&bytes, &len, &cap, len)) return -1;

  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_PROGBITS) continue;
    if (addr[i]) {   // inside the block: addr + size <= len, checked above
      if (with_bytes && s->size) {
        const uint8_t *src = sec_bytes(c, s);
        if (!src) { free(bytes); return tinynv_fail("cubin: section %s's bytes are not readable", s->sname); }
        memcpy(bytes + addr[i], src, s->size);
      }
      continue;
    }
    uint64_t align = s->align > CUDA_SECTION_ALIGN ? s->align : CUDA_SECTION_ALIGN;
    size_t pad = (size_t)((align - len % align) % align);
    // len <= IMAGE_MAX, pad < ALIGN_MAX and size <= IMAGE_MAX, so the sum cannot wrap; the bound is checked here
    if ((uint64_t)len + pad + s->size > IMAGE_MAX) {
      free(bytes);
      return tinynv_fail("cubin: section %s does not fit the %llu MB image bound", s->sname, IMAGE_MAX >> 20);
    }
    if (with_bytes && grow(&bytes, &len, &cap, len + pad + s->size)) { free(bytes); return -1; }
    len += pad;
    if (with_bytes && s->size) {
      const uint8_t *src = sec_bytes(c, s);
      if (!src) { free(bytes); return tinynv_fail("cubin: section %s's bytes are not readable", s->sname); }
      memcpy(bytes + len, src, s->size);
    }
    addr[i] = len;      // and this is what the relocations and the descriptor will refer to
    len += s->size;
  }

  // ZERO-INITIALISED DATA - `.nv.global`, SHT_NOBITS - GOES AFTER EVERYTHING ELSE, AS ZEROES.
  //
  // It used to be placed nowhere. A relocation against an object in it then resolved to the section's own sh_addr
  // (0) plus the symbol's value, i.e. into whatever the loop above had put at the front of the block - measured on the
  // guest's torch, the non-loadable `.debug_frame` - so 5787 relocations in 414 images handed kernels a pointer into
  // another section's bytes. Every one happened to be a 1-byte empty tag object (cute::_1, thrust::seq,
  // cuda::std::ignore) whose address is taken and never dereferenced, which is why nothing failed; the first real
  // zero-initialised __device__ variable would have written into that other section. Appended here AFTER every
  // PROGBITS section, so no section above moves: only the block's length grows, by the NOBITS sizes and their
  // alignment. The bytes are zero because grow() zero-fills everything past the old length, and the whole block is
  // what goes across, so the device sees zeroes too.
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_NOBITS || !s->size) continue;
    if (addr[i]) {                                   // a declared address: honour it like a PROGBITS one, zero-filled
      if (addr[i] + s->size > len) {
        if (with_bytes && grow(&bytes, &len, &cap, (size_t)(addr[i] + s->size))) { free(bytes); return -1; }
        len = (size_t)(addr[i] + s->size);
      }
      continue;
    }
    uint64_t align = s->align > CUDA_SECTION_ALIGN ? s->align : CUDA_SECTION_ALIGN;
    size_t pad = (size_t)((align - len % align) % align);
    if ((uint64_t)len + pad + s->size > IMAGE_MAX) {
      free(bytes);
      return tinynv_fail("cubin: section %s does not fit the %llu MB image bound", s->sname, IMAGE_MAX >> 20);
    }
    if (with_bytes && grow(&bytes, &len, &cap, len + pad + s->size)) { free(bytes); return -1; }
    len += pad;
    addr[i] = len;
    len += s->size;
  }

  // NO TWO PLACED SECTIONS OVERLAP. A NOBITS section declared at an address inside the code had its zeroes and its
  // relocations land on .text.k (verifier, img1 F); two declared PROGBITS sections could likewise overwrite each other.
  // Neither is a layout a compiler produces, and either loads a kernel that is silently wrong: refused.
  int nspan = 0;
  span_t *sp = calloc((size_t)c->nsections, sizeof *sp);
  if (!sp) { free(bytes); return tinynv_fail("out of memory for %d section spans", c->nsections); }
  for (int i = 0; i < c->nsections; i++)
    if (placed(&c->sections[i]) && c->sections[i].size)
      sp[nspan++] = (span_t){addr[i], addr[i] + c->sections[i].size, i};   // bounded by IMAGE_MAX above
  qsort(sp, (size_t)nspan, sizeof *sp, span_cmp);
  for (int k = 1; k < nspan; k++)
    if (sp[k].lo < sp[k - 1].hi) {
      int a = sp[k - 1].i, b = sp[k].i;
      free(sp);
      free(bytes);
      return tinynv_fail("cubin: sections %s [%#llx, %#llx) and %s [%#llx, %#llx) overlap in the image",
                         c->sections[a].sname, (unsigned long long)addr[a],
                         (unsigned long long)(addr[a] + c->sections[a].size), c->sections[b].sname,
                         (unsigned long long)addr[b], (unsigned long long)(addr[b] + c->sections[b].size));
    }
  free(sp);
  *bytes_out = bytes;
  *len_out = len;
  *cap_out = cap;
  return 0;
}

int tinynv_cubin_image(const tinynv_cubin_t *c, const char *kernel, int with_bytes, tinynv_image_t *out) {
  memset(out, 0, sizeof(*out));
  if (!c->sections || !c->img || c->nsections <= 0) return tinynv_fail("cubin: no section table; parse it first");

  // A private copy of the addresses: laying out assigns one to every section that had none, and the cubin itself stays
  // as it was read so a second kernel from the same cubin lays out from the same starting point.
  uint64_t *addr = calloc((size_t)c->nsections, sizeof(uint64_t));
  if (!addr) return tinynv_fail("out of memory for %d section addresses", c->nsections);
  size_t len = 0, cap = 0;
  uint8_t *bytes = NULL;
  if (place(c, addr, with_bytes, &bytes, &len, &cap)) { free(addr); return -1; }

  // Where this kernel's code and constant banks ended up. Bank 0 belongs to the kernel and is named after it; the higher
  // banks belong to the module. The oracle takes whichever ".nv.constant0.*" it meets last, which is right for a cubin
  // holding one kernel and wrong for ours, where a single ggml cubin holds thousands - so bank 0 is matched by name.
  // EXACTLY ONE SECTION OF EACH KIND (the second fresh verifier). With two `.text.<kernel>` sections this took the last
  // and cubin.c's descriptor the first, so the launch and the image disagreed about where the code is; with two
  // sections bound to one bank (`.nv.constant3` and `.nv.constant03`, or two `.nv.constant0.<kernel>`) the last won.
  // Each is refused, as is a bank this driver cannot bind (number 8 or more) and a bank that is not PROGBITS: a NOBITS
  // bank would be given no bytes and so read as whatever followed it, and no compiler output has one (none of the 265
  // cubins on this machine). With one text section, image.c and the descriptor use the same one.
  int found = 0;
  for (int i = 0; i < c->nsections; i++) {
    const char *rest, *sname = c->sections[i].sname;
    if ((rest = after_prefix(sname, ".text.")) && !strcmp(rest, kernel)) {
      if (found++ || c->sections[i].type != SHT_PROGBITS) {
        tinynv_fail("cubin: kernel %s's code is %s: refused, as the launch and the image could use different ones",
                    kernel, found > 1 ? "in more than one section" : "not a PROGBITS section");
        found = -1;
        break;
      }
      out->text_off = addr[i];
    }
    int bank = constbank_of(sname, &rest);
    if (bank == -1) continue;
    if (bank == -2) { tinynv_fail("cubin: %s is not a constant bank's name", sname); found = -1; break; }
    if (*rest && (*rest != '.' || strcmp(rest + 1, kernel))) continue; // another kernel's bank
    if (bank == 0 && !*rest) continue;                                 // a bank 0 with no kernel name is not one
    if (bank >= TINYNV_MAX_CONSTBUFS || c->sections[i].type != SHT_PROGBITS || out->constbuf[bank].used) {
      tinynv_fail("cubin: constant bank %d of kernel %s (%s) is %s", bank, kernel, sname,
                  bank >= TINYNV_MAX_CONSTBUFS ? "past the banks this driver binds"
                  : c->sections[i].type != SHT_PROGBITS ? "not a PROGBITS section" : "bound by two sections");
      found = -1;
      break;
    }
    out->constbuf[bank].off = addr[i];
    out->constbuf[bank].size = c->sections[i].size;
    out->constbuf[bank].used = 1;
  }
  if (found < 0) { free(addr); free(bytes); memset(out, 0, sizeof *out); return -1; }
  if (!found) { free(addr); free(bytes); return tinynv_fail("cubin: no code for a kernel called %s", kernel); }

  // The relocations, resolved to image offsets on both ends: where to write, and what to write there. A layout-only
  // request stops here: they are a property of the image, applied once when it is uploaded, and a caller asking where a
  // second kernel's code sits has no use for another copy of them.
  int cap_rel = 0, skipped = 0;
  if (!with_bytes) { free(addr); out->len = len; return 0; }
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_RELA && s->type != SHT_REL) continue;
    uint64_t ent = s->type == SHT_RELA ? 24 : 16;
    if (s->size % ent) {   // a trailing partial record was ignored (the second fresh verifier)
      tinynv_fail("cubin: %s is %llu bytes, not a whole number of %llu byte records", s->sname,
                  (unsigned long long)s->size, (unsigned long long)ent);
      goto fail;
    }
    const char *target = after_prefix(s->sname, s->type == SHT_RELA ? ".rela" : ".rel");
    // THE TARGET, BY INDEX. A loaded kernel must never come out silently wrong, so a relocation section that is
    // inconsistent or ambiguous refuses the load, and one is skipped only when its target is unambiguously not loaded.
    //   - sh_info names the target (every relocation section of the repo's cubins has it, and it always agrees with the
    //     name). Its name must then be the one the relocation section's own name gives.
    //   - Without a usable sh_info the name is all there is, and exactly one section may have it: the first of two
    //     ".nv.constant3"s, an unplaced one, used to win, and the placed bank's relocations were dropped (verifier img2;
    //     test_image_bounds dup_name_target). A name that matches nothing is refused, not ignored (img1 C).
    //   - Never section 0: a section called just ".rela" names "", the null section's name; the base image.c took
    //     section 0 and wrote 8 bytes before the block (module D's verifier; reloc_null_target).
    int t = -1;
    if (s->info > 0 && s->info < (uint32_t)c->nsections) {
      t = (int)s->info;
      if (!target || strcmp(c->sections[t].sname, target)) {
        tinynv_fail("cubin: %s relocates section %u, %s, which its name does not name", s->sname, s->info,
                    c->sections[t].sname);
        goto fail;
      }
    } else {
      int n = 0;
      for (int j = 1; target && *target && j < c->nsections; j++)
        if (!strcmp(c->sections[j].sname, target)) { if (!n++) t = j; }
      if (n != 1) {
        tinynv_fail("cubin: %s names %s as its target, and %d sections have that name", s->sname,
                    target && *target ? target : "no section", n);
        goto fail;
      }
    }
    // the symbol table this relocation section indexes into: anything else is refused, not skipped (img1 B)
    if (s->link == 0 || s->link >= (uint32_t)c->nsections || c->sections[s->link].type != SHT_SYMTAB) {
      tinynv_fail("cubin: %s's symbol table (section %u) is not a symbol table", s->sname, s->link);
      goto fail;
    }
    const tinynv_section_t *symtab = &c->sections[s->link];
    // A target that is not placed (neither PROGBITS nor NOBITS with a size) has no bytes in the block: it keeps its
    // declared address, 0, and relocating it patched the first bytes of the image - another section's. Nothing of it is
    // uploaded, so there is nothing to patch: skipped, as the oracle skips `.eh_frame`, and said once per image
    // (libicuda/docs/cubin.md, recommendation 2; test_image_bounds reloc_target_not_loaded).
    // Only when the target is UNAMBIGUOUSLY not loaded: exactly one section has its name. With a usable sh_info the
    // index is unambiguous, but a placed section of the same name means the cubin is inconsistent: refused (the
    // verifier's img2 with sh_info naming the unplaced twin).
    // `.eh_frame` is the one exception, kept from the oracle, which skips its relocations although the section is
    // PROGBITS: it is unwinding data, which nothing on the device reads. Checked here, after the target and the symbol
    // table were resolved, so a ".rela.eh_frame" whose sh_info names other bytes is refused above, not dropped.
    int unplaced = !placed(&c->sections[t]), eh = !strcmp(c->sections[t].sname, ".eh_frame");
    if (unplaced || eh) {
      int same = 0;
      for (int j = 1; j < c->nsections; j++) same += !strcmp(c->sections[j].sname, c->sections[t].sname);
      if (same != 1) {
        tinynv_fail("cubin: %s's target %s is not loaded, and %d sections have that name", s->sname,
                    c->sections[t].sname, same);
        goto fail;
      }
      if (!skipped++)
        fprintf(stderr, "tinynv: cubin: relocations of %s skipped: %s\n", s->sname,
                eh ? "the oracle skips .eh_frame (unwinding data)" : "its target is not part of the loaded image");
      continue;
    }
    const uint8_t *rel_bytes = sec_bytes(c, s), *sym_bytes = sec_bytes(c, symtab);
    if (!rel_bytes || !sym_bytes) {
      tinynv_fail("cubin: %s or its symbol table is not inside the %zu byte file", s->sname, c->len);
      goto fail;
    }

    for (uint64_t off = 0; off + ent <= s->size; off += ent) {
      const uint8_t *r = rel_bytes + off;
      uint64_t r_offset = rd64(r), r_info = rd64(r + 8);
      int64_t addend = s->type == SHT_RELA ? (int64_t)rd64(r + 16) : 0;
      uint32_t sym = (uint32_t)(r_info >> 32), type = (uint32_t)r_info;
      if ((uint64_t)sym * 24 + 24 > symtab->size) { tinynv_fail("cubin: relocation names symbol %u, past the table", sym); goto fail; }
      const uint8_t *sy = sym_bytes + (uint64_t)sym * 24;
      uint16_t shndx = (uint16_t)(sy[6] | (sy[7] << 8));
      uint64_t target = 0;
      int undefined = 0;
      if (shndx) {
        // A DEFINED SYMBOL IS IN THE IMAGE: in a placed section, at most at its end. One in an unplaced section, an empty
        // NOBITS section, past its section, or with a special index (SHN_ABS, SHN_COMMON, ...) resolved to the start of
        // the image or beyond its section (verifier img1 A, img2; test_image_bounds sym_not_in_image).
        uint64_t value = rd64(sy + 8);
        if ((int)shndx >= c->nsections || !placed(&c->sections[shndx]) || value > c->sections[shndx].size) {
          tinynv_fail("cubin: a relocation in %s names symbol %u, at %#llx of section %u, which is not in the image",
                      s->sname, sym, (unsigned long long)value, shndx);
          goto fail;
        }
        target = addr[shndx] + value;   // both bounded by IMAGE_MAX
      } else {
        // An undefined symbol: something the cubin references and does not contain. In a cubin there is exactly one
        // kind, and it is worth naming rather than refusing.
        //
        // Every one of the 183 cubins in a full ggml build was swept, and the only undefined symbol any of them
        // relocates against is `vprintf` - 115 times. It is CUDA's device side printf, reached from assert paths, and
        // the real driver supplies it out of its device runtime. This one does not have a device runtime, so there is
        // nothing truthful to point it at: it resolves to zero, which turns a kernel that actually prints into an
        // immediate fault on a null call rather than into a jump somewhere arbitrary.
        //
        // Refusing instead - which is what this did until a real op suite hit it - blocks every quantised model,
        // because one assert path in one header costs the entire decode path. Anything else undefined is still refused,
        // and now by name, because the next one might matter.
        //
        // `__assertfail` IS THE SECOND, AND THE EVIDENCE FOR IT IS TORCH'S (D, cuda-shim-d 124f21a, every sm_120 image
        // of the guest's libtorch_cuda, torch 2.10.0+cu128): 117 of 457 images - 13,964 kernels, the core ops, Indexing
        // and norm and Pow and the unary and compare and activation and loss kernels - relocate against it and against
        // nothing else we lack, besides vprintf. It is CUDA's device-side assert handler, called only when an assert
        // FAILS. The real driver's handler traps the kernel and the context is lost (cudaErrorAssert, sticky); here the
        // call lands on address 0 and faults, which also fails the launch and also loses the context. A different error
        // code, the same consequence, and nothing on a path where no assert fails. The one other undefined symbol in
        // that library, the sm_100 TMA-multicast syscall in a CUTLASS FP8 image, stays refused by name.
        //
        // ZERO MEANS ZERO ON THE DEVICE, which it did not until 2026-09-21. The relocation used to be recorded with a
        // zero target and then written as image_va + target + addend like every other, so the GPU was handed THE
        // IMAGE'S OWN BASE ADDRESS: a kernel that printed would have jumped to the first byte of its own module - the
        // "somewhere arbitrary" this comment claims to prevent. test_reloc checked the word BEFORE relocation, where
        // it is zero, and so could not see it. The relocation is now marked, and tinynv_image_relocate writes an
        // absolute zero (plus the addend) for it.
        const char *name = strtab_name(c, symtab, sy);
        if (!name || (strcmp(name, "vprintf") && strcmp(name, "__assertfail"))) {
          tinynv_fail("cubin: relocation against '%s', a symbol this driver cannot resolve",
                      name && *name ? name : "an unnamed undefined symbol");
          goto fail;
        }
        out->unresolved++;
        undefined = 1;
      }

      // where it writes: eight bytes (both kinds write within the record's eight) inside THE TARGET SECTION as placed,
      // not merely inside the block, so a relocation cannot patch a neighbouring section (test_image_bounds
      // reloc_past_its_section). Module D's reader promises the same (r_offset <= size(t) - 8); this does not rely on it.
      // Checked here so a bad one is refused with the image rather than when it is applied; and the block bound again.
      uint64_t tsize = c->sections[t].size, at = addr[t] + r_offset;
      if (r_offset > tsize || tsize - r_offset < 8 || addr[t] > len || tsize > len - addr[t] || at > len ||
          len - at < 8) {
        tinynv_fail("cubin: a relocation in %s writes at %#llx + %#llx, outside its %llu byte section in the %zu byte "
                    "image", s->sname, (unsigned long long)addr[t], (unsigned long long)r_offset,
                    (unsigned long long)tsize, len);
        goto fail;
      }
      // SHT_REL: THE ADDEND IS THE VALUE ALREADY STORED WHERE IT WRITES (the ELF rule for REL; the second fresh
      // verifier). It was overwritten with S + 0, dropping it: the repo's and ggml's cubins carry 9,103 non-zero ones in
      // `.rel.debug_frame` (their `.rel.nv.constant4` addends are all zero). Read here, for R_CUDA_64, from the section's
      // bytes as placed; `at + 8 <= len` was checked above. A 32-bit half cannot carry its addend implicitly (a high half
      // holds only the top of it), and none of those cubins has one in a REL section: refused.
      if (s->type == SHT_REL) {
        if (type != R_CUDA_64) {
          tinynv_fail("cubin: %s holds a relocation of type %#x, whose implicit addend cannot be read", s->sname, type);
          goto fail;
        }
        addend = (int64_t)rd64(bytes + at);
      }
      if (out->nrelocs == cap_rel) {
        if (cap_rel > (1 << 24)) { tinynv_fail("cubin: more than %d relocations", 1 << 24); goto fail; }
        cap_rel = cap_rel ? cap_rel * 2 : 16;
        tinynv_reloc_t *p = realloc(out->relocs, (size_t)cap_rel * sizeof(*p));
        if (!p) { tinynv_fail("out of memory for relocations"); goto fail; }
        out->relocs = p;
      }
      out->relocs[out->nrelocs++] = (tinynv_reloc_t){.at = at, .target = target,
                                                    .type = type, .addend = addend, .undefined = undefined};
    }
  }

  // NO TWO RELOCATIONS WRITE THE SAME BYTES (the second fresh verifier): which one lands depends on the order they are
  // applied in, so the result is not a property of the cubin. R_CUDA_64 writes [at, at + 8), the 32-bit halves
  // [at + 4, at + 8). None of the 265 cubins on this machine has an overlap.
  if (out->nrelocs > 1) {
    span_t *w = calloc((size_t)out->nrelocs, sizeof *w);
    if (!w) { tinynv_fail("out of memory for %d relocation spans", out->nrelocs); goto fail; }
    for (int k = 0; k < out->nrelocs; k++) {
      uint64_t lo = out->relocs[k].at + (out->relocs[k].type == R_CUDA_64 ? 0 : 4);
      w[k] = (span_t){lo, out->relocs[k].at + 8, k};
    }
    qsort(w, (size_t)out->nrelocs, sizeof *w, span_cmp);
    for (int k = 1; k < out->nrelocs; k++)
      if (w[k].lo < w[k - 1].hi) {
        unsigned long long a1 = w[k - 1].lo, a2 = w[k].lo;
        free(w);
        tinynv_fail("cubin: two relocations write overlapping bytes (at %#llx and %#llx)", a1, a2);
        goto fail;
      }
    free(w);
  }

  free(addr);
  out->bytes = bytes;
  out->len = len;
  return 0;

fail:   // audit L13: every refusal above used to return with the block, the addresses and the relocations still held
  free(addr);
  free(bytes);
  tinynv_image_free(out);
  return -1;
}

int tinynv_image_relocate(tinynv_image_t *im, uint64_t image_va) {
  for (int i = 0; i < im->nrelocs; i++) {
    const tinynv_reloc_t *r = &im->relocs[i];
    // An undefined symbol's value is an absolute zero, not an offset into this image: S + A with S = 0.
    uint64_t v = (r->undefined ? 0 : image_va + r->target) + (uint64_t)r->addend;
    switch (r->type) {
      case R_CUDA_64:
        if (r->at > im->len || im->len - r->at < 8) return tinynv_fail("relocation at %#llx is past the image", (unsigned long long)r->at);
        wr64(im->bytes + r->at, v);
        break;
      // these two write into the word after the one the record names, which is the instruction's immediate field
      case R_CUDA_32_LO:
      case R_CUDA_32_HI:
        if (r->at > im->len || im->len - r->at < 8) return tinynv_fail("relocation at %#llx is past the image", (unsigned long long)r->at);
        wr32(im->bytes + r->at + 4, (uint32_t)(r->type == R_CUDA_32_HI ? v >> 32 : v));
        break;
      default: return tinynv_fail("relocation type %#x is one this driver does not know", r->type);
    }
  }
  return 0;
}

void tinynv_image_free(tinynv_image_t *im) {
  free(im->bytes);
  free(im->relocs);
  memset(im, 0, sizeof(*im));
}

// A DATA SYMBOL'S PLACE IN THE LOADABLE IMAGE - what cuModuleGetGlobal / cuLibraryGetGlobal answer, before the
// module's device address is added. cuBLAS asks for exactly one today: `cublas::internal::deviceConstants`, and without
// it cublasCreate returns ALLOC_FAILED (C's H2 enumeration). In libcublasLt's 13,616-byte sm_120 image it is an OBJECT
// symbol, LOCAL binding, 112 bytes at offset 0 of `.nv.global.init` - so locals are found (the real driver answers
// this one), and the size is the SYMBOL's own st_size, never a guess or the section's size.
//
// The offset comes from place(), the one layout tinynv_cubin_image builds with, so the address a caller gets is the
// address every relocation against the same symbol was written with.
//
// Refused, each by name: a name no symbol table carries; a symbol that is not an object (a kernel's name, say); and an
// object in a section that is not part of the loadable block. Zero-initialised `.nv.global` (SHT_NOBITS) IS part of it:
// place() appends it as zeroes after the PROGBITS sections.
int tinynv_cubin_global(const tinynv_cubin_t *c, const char *name, uint64_t *image_off, uint64_t *size) {
  if (!c->sections || !c->img || !name) return tinynv_fail("cubin: no section table, or no name to look for");
  // A name must identify one object across all symbol tables; returning the first silently chooses an arbitrary global.
  int objects = 0;
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *symtab = &c->sections[i];
    if (symtab->type != SHT_SYMTAB) continue;
    const uint8_t *bytes = sec_bytes(c, symtab);
    if (!bytes) return tinynv_fail("cubin: symbol table %s is not inside the %zu byte file", symtab->sname, c->len);
    for (uint64_t off = 0; off + 24 <= symtab->size; off += 24) {
      const uint8_t *sym = bytes + off;
      const char *n = strtab_name(c, symtab, sym);
      if (n && !strcmp(n, name) && (sym[4] & 0xf) == 1 && ++objects > 1)
        return tinynv_fail("cubin: duplicate data objects named '%s'", name);
    }
  }
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *symtab = &c->sections[i];
    if (symtab->type != SHT_SYMTAB) continue;
    const uint8_t *sym_bytes = sec_bytes(c, symtab);
    if (!sym_bytes) return tinynv_fail("cubin: symbol table %s is not inside the %zu byte file", symtab->sname, c->len);
    for (uint64_t off = 0; off + 24 <= symtab->size; off += 24) {
      const uint8_t *sy = sym_bytes + off;
      const char *n = strtab_name(c, symtab, sy);
      if (!n || strcmp(n, name)) continue;
      unsigned type = sy[4] & 0xf;
      uint16_t shndx = (uint16_t)(sy[6] | (sy[7] << 8));
      uint64_t value = rd64(sy + 8), sz = rd64(sy + 16);
      if (type != 1 /* STT_OBJECT */)
        return tinynv_fail("cubin: '%s' is a symbol of type %u, not a data object, so it has no global to hand out", name, type);
      if (!shndx || (int)shndx >= c->nsections)
        return tinynv_fail("cubin: '%s' is not defined in this module (section index %u)", name, shndx);
      const tinynv_section_t *s = &c->sections[shndx];
      if (!placed(s))
        return tinynv_fail("cubin: '%s' lives in %s, a section of type %u and %llu bytes that is not part of the "
                           "loadable image", name, s->sname, s->type, (unsigned long long)s->size);
      if (value > s->size || sz > s->size - value)
        return tinynv_fail("cubin: '%s' claims %llu bytes at %llu of %s, which holds %llu", name, (unsigned long long)sz,
                           (unsigned long long)value, s->sname, (unsigned long long)s->size);
      uint64_t *addr = calloc((size_t)c->nsections, sizeof(uint64_t));
      if (!addr) return tinynv_fail("out of memory for %d section addresses", c->nsections);
      uint8_t *bytes = NULL;
      size_t len = 0, cap = 0;
      if (place(c, addr, 0, &bytes, &len, &cap)) { free(addr); return -1; }
      *image_off = addr[shndx] + value;
      *size = sz;
      free(addr);
      return 0;
    }
  }
  return tinynv_fail("cubin: no global named '%s' in this module", name);
}
