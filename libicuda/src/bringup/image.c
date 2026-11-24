// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/image.c.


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
#define CUDA_SECTION_ALIGN 128


#define IMAGE_MAX TINYNV_CUBIN_IMAGE_MAX
#define ALIGN_MAX (1ull << 20)


#define R_CUDA_64 2
#define R_CUDA_32_LO 0x38
#define R_CUDA_32_HI 0x39

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }


static int in_file(const tinynv_cubin_t *c, const tinynv_section_t *s) {
  return c->img && s->off <= c->len && s->size <= c->len - s->off;
}


static const uint8_t *sec_bytes(const tinynv_cubin_t *c, const tinynv_section_t *s) {
  if (!in_file(c, s)) return NULL;
  uint64_t n = 0;
  const uint8_t *p = tinynv_cubin_bytes(c, (int)(s - c->sections), &n);
  return p && n == s->size ? p : NULL;
}


static const char *strtab_name(const tinynv_cubin_t *c, const tinynv_section_t *symtab, const uint8_t *sym) {
  if (c->nsections <= 0 || symtab->link >= (uint32_t)c->nsections) return NULL;
  const tinynv_section_t *str = &c->sections[symtab->link];
  const uint8_t *tab = sec_bytes(c, str);
  if (!tab) return NULL;
  uint32_t at = rd32(sym);
  if (at >= str->size) return NULL;
  const char *n = (const char *)tab + at;
  return memchr(n, 0, (size_t)(str->size - at)) ? n : NULL;
}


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


static int constbank_of(const char *name, const char **rest) {
  const char *p = after_prefix(name, ".nv.constant");
  if (!p || *p < '0' || *p > '9') return -1;
  if (p[0] == '0' && p[1] >= '0' && p[1] <= '9') return -2;
  int n = 0, digits = 0;
  while (*p >= '0' && *p <= '9') {
    if (++digits > 6) return -2;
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


  (void)len;
  memset(p + *cap, 0, cap2 - *cap);
  *buf = p;
  *cap = cap2;
  return 0;
}


static int place(const tinynv_cubin_t *c, uint64_t *addr, int with_bytes, uint8_t **bytes_out, size_t *len_out,
                 size_t *cap_out) {
  for (int i = 0; i < c->nsections; i++) addr[i] = c->sections[i].addr;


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
    if (addr[i]) {
      if (with_bytes && s->size) {
        const uint8_t *src = sec_bytes(c, s);
        if (!src) { free(bytes); return tinynv_fail("cubin: section %s's bytes are not readable", s->sname); }
        memcpy(bytes + addr[i], src, s->size);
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
    if (with_bytes && s->size) {
      const uint8_t *src = sec_bytes(c, s);
      if (!src) { free(bytes); return tinynv_fail("cubin: section %s's bytes are not readable", s->sname); }
      memcpy(bytes + len, src, s->size);
    }
    addr[i] = len;
    len += s->size;
  }


  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_NOBITS || !s->size) continue;
    if (addr[i]) {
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


  int nspan = 0;
  span_t *sp = calloc((size_t)c->nsections, sizeof *sp);
  if (!sp) { free(bytes); return tinynv_fail("out of memory for %d section spans", c->nsections); }
  for (int i = 0; i < c->nsections; i++)
    if (placed(&c->sections[i]) && c->sections[i].size)
      sp[nspan++] = (span_t){addr[i], addr[i] + c->sections[i].size, i};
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


  uint64_t *addr = calloc((size_t)c->nsections, sizeof(uint64_t));
  if (!addr) return tinynv_fail("out of memory for %d section addresses", c->nsections);
  size_t len = 0, cap = 0;
  uint8_t *bytes = NULL;
  if (place(c, addr, with_bytes, &bytes, &len, &cap)) { free(addr); return -1; }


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
    if (*rest && (*rest != '.' || strcmp(rest + 1, kernel))) continue;
    if (bank == 0 && !*rest) continue;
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


  int cap_rel = 0, skipped = 0;
  if (!with_bytes) { free(addr); out->len = len; return 0; }
  for (int i = 0; i < c->nsections; i++) {
    const tinynv_section_t *s = &c->sections[i];
    if (s->type != SHT_RELA && s->type != SHT_REL) continue;
    uint64_t ent = s->type == SHT_RELA ? 24 : 16;
    if (s->size % ent) {
      tinynv_fail("cubin: %s is %llu bytes, not a whole number of %llu byte records", s->sname,
                  (unsigned long long)s->size, (unsigned long long)ent);
      goto fail;
    }
    const char *target = after_prefix(s->sname, s->type == SHT_RELA ? ".rela" : ".rel");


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

    if (s->link == 0 || s->link >= (uint32_t)c->nsections || c->sections[s->link].type != SHT_SYMTAB) {
      tinynv_fail("cubin: %s's symbol table (section %u) is not a symbol table", s->sname, s->link);
      goto fail;
    }
    const tinynv_section_t *symtab = &c->sections[s->link];


    // `.eh_frame` is the one exception, kept from the oracle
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


        uint64_t value = rd64(sy + 8);
        if ((int)shndx >= c->nsections || !placed(&c->sections[shndx]) || value > c->sections[shndx].size) {
          tinynv_fail("cubin: a relocation in %s names symbol %u, at %#llx of section %u, which is not in the image",
                      s->sname, sym, (unsigned long long)value, shndx);
          goto fail;
        }
        target = addr[shndx] + value;
      } else {


        const char *name = strtab_name(c, symtab, sy);
        if (!name || (strcmp(name, "vprintf") && strcmp(name, "__assertfail"))) {
          tinynv_fail("cubin: relocation against '%s', a symbol this driver cannot resolve",
                      name && *name ? name : "an unnamed undefined symbol");
          goto fail;
        }
        out->unresolved++;
        undefined = 1;
      }


      uint64_t tsize = c->sections[t].size, at = addr[t] + r_offset;
      if (r_offset > tsize || tsize - r_offset < 8 || addr[t] > len || tsize > len - addr[t] || at > len ||
          len - at < 8) {
        tinynv_fail("cubin: a relocation in %s writes at %#llx + %#llx, outside its %llu byte section in the %zu byte "
                    "image", s->sname, (unsigned long long)addr[t], (unsigned long long)r_offset,
                    (unsigned long long)tsize, len);
        goto fail;
      }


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

fail:
  free(addr);
  free(bytes);
  tinynv_image_free(out);
  return -1;
}

int tinynv_image_relocate(tinynv_image_t *im, uint64_t image_va) {
  for (int i = 0; i < im->nrelocs; i++) {
    const tinynv_reloc_t *r = &im->relocs[i];

    uint64_t v = (r->undefined ? 0 : image_va + r->target) + (uint64_t)r->addend;
    switch (r->type) {
      case R_CUDA_64:
        if (r->at > im->len || im->len - r->at < 8) return tinynv_fail("relocation at %#llx is past the image", (unsigned long long)r->at);
        wr64(im->bytes + r->at, v);
        break;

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


int tinynv_cubin_global(const tinynv_cubin_t *c, const char *name, uint64_t *image_off, uint64_t *size) {
  if (!c->sections || !c->img || !name) return tinynv_fail("cubin: no section table, or no name to look for");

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
      if (type != 1)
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
