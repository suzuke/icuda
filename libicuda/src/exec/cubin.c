// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/cubin.c; REWRITTEN for module D as one bounds-checked reader.


#include "cubin.h"
#include "tinynv_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define EIFMT_HVAL 0x03
#define EIFMT_SVAL 0x04
#define EIATTR_PARAM_CBANK 0x0a
#define EIATTR_CBANK_PARAM_SIZE 0x19
#define EIATTR_KPARAM_INFO 0x17
#define EIATTR_MAX_THREADS 0x05
#define EIATTR_REGCOUNT 0x2f
#define EIATTR_MIN_STACK_SIZE 0x12
#define EIATTR_CTA_PER_CLUSTER 0x3d
#define EIATTR_EXPLICIT_CLUSTER 0x3e
#define EIATTR_MAX_CLUSTER_RANK 0x3f
#define EIATTR_NUM_BARRIERS 0x4c

#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define SHT_RELA 4
#define SHT_NOBITS 8
#define SHT_REL 9
#define STT_OBJECT 1
#define SHN_LORESERVE 0xff00u
#define SYM_BYTES 24u
#define CUDA_SECTION_ALIGN 128u

typedef tinynv_section_t sec_t;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }


static int span_ok(uint64_t off, uint64_t size, uint64_t len) { return off <= len && size <= len - off; }

static int add_ok(uint64_t a, uint64_t b, uint64_t *out) { return !__builtin_add_overflow(a, b, out); }


static int in_file(const sec_t *s) { return s->type != SHT_NOBITS; }


static const char *str_at(const uint8_t *img, const sec_t *tab, uint32_t idx) {
  if (!in_file(tab) || idx >= tab->size) return NULL;
  const char *s = (const char *)img + tab->off + idx;
  return memchr(s, 0, (size_t)(tab->size - idx)) ? s : NULL;
}

static const char *after_prefix(const char *s, const char *prefix) {
  size_t n = strlen(prefix);
  return strncmp(s, prefix, n) ? NULL : s + n;
}


static int is_kernel_text(const sec_t *s) { return s->type == SHT_PROGBITS && !strncmp(s->sname, ".text.", 6); }


static int parse_kernel_info(tinynv_kernel_desc_t *k, const uint8_t *p, uint64_t size) {
  uint64_t at = 0;
  while (size - at >= 4) {
    uint8_t fmt = p[at], attr = p[at + 1];
    uint16_t val = rd16(p + at + 2);
    uint64_t plen = fmt == EIFMT_SVAL ? val : 0;
    if (plen > size - at - 4) return tinynv_fail("cubin: %s: attribute %#x runs past its section", k->name, attr);
    const uint8_t *payload = p + at + 4;

    if (attr == EIATTR_PARAM_CBANK && plen >= 8) {
      k->param_base = rd16(payload + 4);
      if (!k->param_size) k->param_size = rd16(payload + 6);
    } else if (attr == EIATTR_CBANK_PARAM_SIZE && fmt == EIFMT_HVAL) {
      k->param_size = val;
    } else if (attr == EIATTR_KPARAM_INFO && plen >= 12) {

      uint16_t ordinal = rd16(payload + 4), offset = rd16(payload + 6);
      uint32_t bits = rd32(payload + 8);
      if (ordinal >= TINYNV_MAX_PARAMS) return tinynv_fail("cubin: %s: parameter %u is beyond the %d we handle", k->name, ordinal, TINYNV_MAX_PARAMS);
      k->params[ordinal].offset = offset;
      k->params[ordinal].size = bits >> 18;
      if (ordinal + 1 > (uint32_t)k->nparams) k->nparams = ordinal + 1;
    } else if (attr == EIATTR_MAX_THREADS && plen >= 12) {

      uint64_t t = (uint64_t)rd32(payload) * rd32(payload + 4), z = rd32(payload + 8);
      t = t && z > UINT64_MAX / t ? UINT64_MAX : t * z;
      k->max_threads = t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
    } else if (attr == EIATTR_CTA_PER_CLUSTER && plen >= 12) {
      k->cluster_dim[0] = rd32(payload); k->cluster_dim[1] = rd32(payload + 4); k->cluster_dim[2] = rd32(payload + 8);
    } else if (attr == EIATTR_EXPLICIT_CLUSTER) {
      k->explicit_cluster = 1;
    } else if (attr == EIATTR_MAX_CLUSTER_RANK && plen >= 4) {
      k->max_cluster_rank = rd32(payload);
    } else if (attr == EIATTR_NUM_BARRIERS) {
      k->num_barriers = fmt == EIFMT_SVAL ? 0 : (fmt == 2 ? p[at + 2] : val);
    }
    at += 4 + plen;
  }
  return 0;
}


static int check_params(const tinynv_kernel_desc_t *k, int have_const0) {
  for (int i = 0; i < k->nparams; i++) {
    uint64_t end = (uint64_t)k->params[i].offset + k->params[i].size;
    if (end > k->param_size)
      return tinynv_fail("cubin: %s: parameter %d at %u + %u is outside its %u-byte parameter block", k->name, i,
                         k->params[i].offset, k->params[i].size, k->param_size);
  }
  if (!have_const0) {
    if (k->param_size) return tinynv_fail("cubin: %s: %u bytes of parameters and no constant bank 0 to hold them", k->name, k->param_size);
    return 0;
  }
  if ((uint64_t)k->param_base + k->param_size > k->const0_size)
    return tinynv_fail("cubin: %s: its parameters at %#x + %u do not fit its %llu-byte constant bank 0", k->name, k->param_base,
                       k->param_size, (unsigned long long)k->const0_size);
  return 0;
}


typedef struct { const char *name; int k; } kidx_t;
static int kidx_cmp(const void *a, const void *b) { return strcmp(((const kidx_t *)a)->name, ((const kidx_t *)b)->name); }
static int find_kernel(const kidx_t *idx, int n, const char *name) {
  int lo = 0, hi = n - 1;
  while (lo <= hi) {
    int mid = lo + (hi - lo) / 2, r = strcmp(idx[mid].name, name);
    if (!r) return idx[mid].k;
    if (r < 0) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}


static int read_sections(const uint8_t *img, size_t len, sec_t **out, int *nout) {
  uint64_t shoff = rd64(img + 0x28);
  uint16_t shent = rd16(img + 0x3a), shnum = rd16(img + 0x3c), shstrndx = rd16(img + 0x3e);
  if (shent < 0x40) return tinynv_fail("cubin: section headers of %u bytes, where an ELF64 header is 64", shent);


  if (!shnum || shnum >= SHN_LORESERVE || shstrndx >= shnum)
    return tinynv_fail("cubin: %u section headers with the names in %u: not a section table this reader takes", shnum, shstrndx);
  if (!span_ok(shoff, (uint64_t)shent * shnum, len)) return tinynv_fail("cubin: section headers are out of range");

  sec_t *sec = calloc(shnum, sizeof(sec_t));
  if (!sec) return tinynv_fail("cubin: out of memory for %u section headers", shnum);
  uint64_t span = 0, sum = 0;
  for (int i = 0; i < shnum; i++) {
    const uint8_t *sh = img + shoff + (uint64_t)i * shent;
    sec[i] = (sec_t){.name = rd32(sh), .type = rd32(sh + 4), .flags = rd64(sh + 8), .addr = rd64(sh + 0x10),
                     .off = rd64(sh + 0x18), .size = rd64(sh + 0x20), .link = rd32(sh + 0x28), .info = rd32(sh + 0x2c),
                     .align = rd64(sh + 0x30), .entsize = rd64(sh + 0x38)};

    if (in_file(&sec[i]) && !span_ok(sec[i].off, sec[i].size, len)) {
      int rc = tinynv_fail("cubin: section %d (%llu bytes at %#llx) is out of the %zu-byte file", i,
                           (unsigned long long)sec[i].size, (unsigned long long)sec[i].off, len);
      free(sec);
      return rc;
    }
    uint64_t end, step, pad = sec[i].align > CUDA_SECTION_ALIGN ? sec[i].align : CUDA_SECTION_ALIGN;
    if (!add_ok(sec[i].addr, sec[i].size, &end) || end > TINYNV_CUBIN_IMAGE_MAX || pad > TINYNV_CUBIN_IMAGE_MAX ||
        !add_ok(sec[i].size, pad, &step) || !add_ok(sum, step, &sum) || sum > TINYNV_CUBIN_IMAGE_MAX) {
      int rc = tinynv_fail("cubin: section %d (%llu bytes at address %#llx, aligned to %llu) does not fit a %llu-byte image",
                           i, (unsigned long long)sec[i].size, (unsigned long long)sec[i].addr,
                           (unsigned long long)sec[i].align, (unsigned long long)TINYNV_CUBIN_IMAGE_MAX);
      free(sec);
      return rc;
    }
    if (end > span) span = end;


    if ((sec[i].type == SHT_PROGBITS || sec[i].type == SHT_NOBITS) && sec[i].addr && !sec[i].size) {
      int rc = tinynv_fail("cubin: section %d declares address %#llx and holds nothing", i, (unsigned long long)sec[i].addr);
      free(sec);
      return rc;
    }
  }
  if (span > TINYNV_CUBIN_IMAGE_MAX - sum) {
    free(sec);
    return tinynv_fail("cubin: its sections could lay out to more than %llu bytes", (unsigned long long)TINYNV_CUBIN_IMAGE_MAX);
  }
  if (!in_file(&sec[shstrndx])) { free(sec); return tinynv_fail("cubin: the section names are not in the file"); }
  for (int i = 0; i < shnum; i++) {
    sec[i].sname = str_at(img, &sec[shstrndx], sec[i].name);
    if (!sec[i].sname) sec[i].sname = "";
  }
  *out = sec;
  *nout = shnum;
  return 0;
}


static int check_links(const sec_t *sec, int n, const uint8_t *img) {
  for (int i = 0; i < n; i++) {
    const sec_t *s = &sec[i];
    if (s->type == SHT_SYMTAB) {
      if (s->link >= (uint32_t)n || !in_file(&sec[s->link]))
        return tinynv_fail("cubin: symbol table %s names its strings in section %u, which is not in the file", s->sname, s->link);
      for (uint64_t o = 0; s->size - o >= SYM_BYTES; o += SYM_BYTES) {
        const uint8_t *sy = img + s->off + o;
        uint16_t shndx = rd16(sy + 6);
        uint64_t value = rd64(sy + 8), size = rd64(sy + 16);

        if ((sy[4] & 0xf) == STT_OBJECT && shndx && shndx < (uint32_t)n &&
            (value > sec[shndx].size || size > sec[shndx].size - value))
          return tinynv_fail("cubin: object symbol %llu claims %llu bytes at %llu of %s, which holds %llu",
                             (unsigned long long)(o / SYM_BYTES), (unsigned long long)size, (unsigned long long)value,
                             sec[shndx].sname, (unsigned long long)sec[shndx].size);
      }
    }
    if (s->type != SHT_REL && s->type != SHT_RELA) continue;
    uint64_t ent = s->type == SHT_RELA ? 24 : 16;
    const char *tname = after_prefix(s->sname, s->type == SHT_RELA ? ".rela" : ".rel");


    int t_name = -1;
    for (int j = 0; tname && j < n; j++) if (!strcmp(sec[j].sname, tname)) { t_name = j; break; }
    if (!s->info || s->info >= (uint32_t)n || t_name != (int)s->info)
      return tinynv_fail("cubin: %s relocates section %u by sh_info and %d by its name; they must be the same section",
                         s->sname, s->info, t_name);
    int t_info = (int)s->info;
    if (sec[t_info].type != SHT_PROGBITS)
      return tinynv_fail("cubin: %s relocates section %d (%s, type %#x), which is not code or data in the image", s->sname,
                         t_info, sec[t_info].sname, sec[t_info].type);
    const sec_t *symtab = s->link < (uint32_t)n && sec[s->link].type == SHT_SYMTAB ? &sec[s->link] : NULL;
    for (uint64_t o = 0; s->size - o >= ent; o += ent) {
      const uint8_t *r = img + s->off + o;
      uint64_t r_offset = rd64(r);
      uint32_t sym = (uint32_t)(rd64(r + 8) >> 32);

      if (sec[t_info].size < 8 || r_offset > sec[t_info].size - 8)
        return tinynv_fail("cubin: %s: a relocation at %#llx writes past %s (%llu bytes)", s->sname,
                           (unsigned long long)r_offset, sec[t_info].sname, (unsigned long long)sec[t_info].size);
      if (symtab && (uint64_t)sym >= symtab->size / SYM_BYTES)
        return tinynv_fail("cubin: %s: a relocation names symbol %u, past the table", s->sname, sym);
    }
  }
  return 0;
}

int tinynv_cubin_parse(const void *data, size_t len, tinynv_cubin_t *out) {
  const uint8_t *img = data;
  memset(out, 0, sizeof(*out));
  if (!img || len < 0x40 || memcmp(img, "\177ELF", 4) != 0 || img[4] != 2 || img[5] != 1)
    return tinynv_fail("cubin: not a little endian 64 bit elf");
  if (len > TINYNV_CUBIN_IMAGE_MAX)
    return tinynv_fail("cubin: %zu bytes, over the %llu this driver loads", len, (unsigned long long)TINYNV_CUBIN_IMAGE_MAX);
  if (rd16(img + 0x12) != 190) return tinynv_fail("cubin: e_machine %u is not EM_CUDA", rd16(img + 0x12));


  uint32_t eflags = rd32(img + 0x30);
  uint32_t sm_arch = img[7] == 0x33 ? (eflags & 0xff) : ((eflags >> 8) & 0xff);

  sec_t *sec = NULL;
  int shnum = 0;
  if (read_sections(img, len, &sec, &shnum)) return -1;
  if (check_links(sec, shnum, img)) { free(sec); return -1; }
  out->img = img;
  out->len = len;
  out->sm_arch = sm_arch;
  out->nsections = shnum;
  out->sections = sec;


  int nk = 0;
  for (int i = 0; i < shnum; i++) if (is_kernel_text(&sec[i])) nk++;
  if (!nk) { tinynv_cubin_free(out); return tinynv_fail("cubin: no kernels"); }
  out->kernels = calloc((size_t)nk, sizeof(tinynv_kernel_desc_t));
  kidx_t *idx = calloc((size_t)nk, sizeof(kidx_t));
  int *have_c0 = calloc((size_t)nk, sizeof(int));
  if (!out->kernels || !idx || !have_c0) {
    free(idx);
    free(have_c0);
    tinynv_cubin_free(out);
    return tinynv_fail("cubin: out of memory for %d kernels", nk);
  }
  int rc = 0;
  for (int i = 0; i < shnum && !rc; i++) {
    if (!is_kernel_text(&sec[i])) continue;
    tinynv_kernel_desc_t *k = &out->kernels[out->nkernels];
    if (!(k->name = strdup(sec[i].sname + 6))) { rc = tinynv_fail("cubin: out of memory"); break; }
    idx[out->nkernels] = (kidx_t){k->name, out->nkernels};
    out->nkernels++;
    k->text_off = sec[i].off;
    k->text_size = sec[i].size;
  }
  if (!rc) qsort(idx, (size_t)nk, sizeof(kidx_t), kidx_cmp);
  for (int i = 1; i < nk && !rc; i++)
    if (!strcmp(idx[i - 1].name, idx[i].name)) rc = tinynv_fail("cubin: two kernels are named %s", idx[i].name);


  for (int j = 0; j < shnum && !rc; j++) {
    const char *rest;
    int kk;
    if ((rest = after_prefix(sec[j].sname, ".nv.constant0.")) && (kk = find_kernel(idx, nk, rest)) >= 0) {
      if (sec[j].type != SHT_PROGBITS) { rc = tinynv_fail("cubin: %s is not PROGBITS", sec[j].sname); break; }
      out->kernels[kk].const0_off = sec[j].off;
      out->kernels[kk].const0_size = sec[j].size;
      have_c0[kk] = 1;
    } else if ((rest = after_prefix(sec[j].sname, ".nv.shared.")) && (kk = find_kernel(idx, nk, rest)) >= 0) {
      if (sec[j].size > UINT32_MAX)
        rc = tinynv_fail("cubin: %s: %llu bytes of shared memory", sec[j].sname, (unsigned long long)sec[j].size);
      else out->kernels[kk].static_smem = (uint32_t)sec[j].size;
    } else if ((rest = after_prefix(sec[j].sname, ".nv.info.")) && (kk = find_kernel(idx, nk, rest)) >= 0) {
      if (!in_file(&sec[j])) rc = tinynv_fail("cubin: %s is not in the file", sec[j].sname);
      else rc = parse_kernel_info(&out->kernels[kk], img + sec[j].off, sec[j].size);
    }
  }


  for (int i = 0; i < shnum && !rc; i++) {
    if (strcmp(sec[i].sname, ".nv.info") || !in_file(&sec[i])) continue;
    const uint8_t *p = img + sec[i].off;
    uint64_t size = sec[i].size;
    for (uint64_t at = 0; size - at >= 4;) {
      uint8_t attr = p[at + 1];
      uint64_t plen = p[at] == EIFMT_SVAL ? rd16(p + at + 2) : 0;
      if (plen > size - at - 4) break;
      const uint8_t *payload = p + at + 4;
      if ((attr == EIATTR_REGCOUNT || attr == EIATTR_MIN_STACK_SIZE) && plen >= 8) {

        uint32_t sym = rd32(payload), count = rd32(payload + 4);
        for (int s = 0; s < shnum; s++) {

          if (sec[s].type != SHT_SYMTAB || (uint64_t)sym >= sec[s].size / SYM_BYTES) continue;
          const char *nm = str_at(img, &sec[sec[s].link], rd32(img + sec[s].off + (uint64_t)sym * SYM_BYTES));
          int kk = nm ? find_kernel(idx, nk, nm) : -1;
          if (kk < 0) continue;
          if (attr == EIATTR_REGCOUNT) out->kernels[kk].regs = count;
          else out->kernels[kk].min_stack = count;
        }
      }
      at += 4 + plen;
    }
  }
  for (int kk = 0; kk < out->nkernels && !rc; kk++) rc = check_params(&out->kernels[kk], have_c0[kk]);
  free(have_c0);
  free(idx);
  if (rc) { tinynv_cubin_free(out); return -1; }


  out->ptx_version = -1;
  for (int i = 0; i < shnum; i++) {
    if (!strcmp(sec[i].sname, ".nv.constant3")) out->const3_size = sec[i].size;
    if ((!strcmp(sec[i].sname, ".note.nv.cuinfo") || !strcmp(sec[i].sname, ".note.nv.cuver")) && in_file(&sec[i]) &&
        sec[i].size >= 16) {
      uint32_t namesz = rd32(img + sec[i].off);
      uint64_t at = 12 + (((uint64_t)namesz + 3) & ~3ull) + 2;
      if (at + 2 <= sec[i].size) out->ptx_version = rd16(img + sec[i].off + at);
    }
  }
  if (out->ptx_version < 0 && img[7] == 0x33) out->ptx_version = (int)((eflags >> 16) & 0xff);
  return 0;
}

void tinynv_cubin_free(tinynv_cubin_t *c) {
  for (int i = 0; c->kernels && i < c->nkernels; i++) free(c->kernels[i].name);
  free(c->kernels);
  free(c->sections);
  c->kernels = NULL;
  c->sections = NULL;
  c->nkernels = c->nsections = 0;
}

const uint8_t *tinynv_cubin_bytes(const tinynv_cubin_t *c, int i, uint64_t *size) {
  if (!c->sections || i < 0 || i >= c->nsections || !in_file(&c->sections[i])) return NULL;
  if (size) *size = c->sections[i].size;
  return c->img + c->sections[i].off;
}

const tinynv_kernel_desc_t *tinynv_cubin_kernel(const tinynv_cubin_t *c, const char *name) {
  for (int i = 0; name && i < c->nkernels; i++) if (!strcmp(c->kernels[i].name, name)) return &c->kernels[i];
  tinynv_fail("cubin: no kernel named %s", name ? name : "(null)");
  return NULL;
}


#define TNV_REGS_PER_BLOCK      65536u
#define TNV_REG_GRANULARITY     256u
#define TNV_REG_MAX_PER_THREAD  256u
#define TNV_SUBPARTITIONS       4u
uint32_t tinynv_kernel_thread_limit(const tinynv_kernel_desc_t *d) {
  uint32_t bound = d->max_threads && d->max_threads < 1024 ? d->max_threads : 1024;
  if (d->regs > TNV_REG_MAX_PER_THREAD) return 0;
  uint32_t per_warp = (d->regs * 32u + TNV_REG_GRANULARITY - 1) / TNV_REG_GRANULARITY * TNV_REG_GRANULARITY;
  if (!per_warp) return bound;
  uint32_t fit = 0;
  for (uint32_t w = 1; w <= 32; w++) {
    uint32_t rounded = (w + TNV_SUBPARTITIONS - 1) / TNV_SUBPARTITIONS * TNV_SUBPARTITIONS;
    if (per_warp * rounded > TNV_REGS_PER_BLOCK || per_warp * w > TNV_REGS_PER_BLOCK) break;
    fit = w * 32;
  }
  return fit < bound ? fit : bound;
}
