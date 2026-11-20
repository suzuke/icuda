// fuzz_image: tinynv_cubin_image + tinynv_image_relocate against a reference model (the second fresh verifier's
// generator and model, sfuzz.c, brought up to the refusal rules it asked for). The rule under test: a loaded kernel
// never comes out silently wrong. Every input is a section table the generator builds from the fuzzer's bytes - real
// cubin section names, duplicates, wrong types, bad links and infos, partial and overlapping relocation records, REL
// and RELA, defined and undefined symbols - and the model, written separately from image.c, says whether the cubin
// must be refused and, if not, exactly which bytes the relocated image holds. Broken when they disagree on any of:
// refused or not, the image's bytes and length, the kernel's text offset, each constant bank's offset, size and use.
// Also broken when the layout-only request (with_bytes 0) disagrees with the full one about the layout.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cubin.h"
#include "fuzz.h"

#define FL 0x10000
#define BOUND TINYNV_CUBIN_IMAGE_MAX   // the block bound image.c lays out against (the reader's, cubin.h)
#define MAXS 16
static uint8_t file[FL];
static tinynv_section_t sec[MAXS];
static char names[MAXS][64];
static int ns;

// The choices come from the fuzzer's input, eight bytes at a time, so coverage steers the generator; past its end, and
// for the file's filler bytes, from a generator seeded by the input.
static const uint8_t *in;
static size_t in_n, in_at;
static uint64_t xs;
static uint64_t xr(void) { xs ^= xs << 13; xs ^= xs >> 7; xs ^= xs << 17; return xs; }
static uint64_t R(void) {
  if (in_at + 8 <= in_n) { uint64_t v; memcpy(&v, in + in_at, 8); in_at += 8; return v; }
  return xr();
}
static int P(int n) { return (int)(R() % (uint64_t)n) == 0; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// ---------------- the reference model ----------------
typedef struct {
  int refuse;
  uint8_t *bytes;
  size_t len;
  uint64_t text_off, cb_off[8], cb_size[8];
  int cb_used[8];
} ref_t;
static int isplaced(int i) { return sec[i].type == 1 || (sec[i].type == 8 && sec[i].size); }
static int pow2ok(uint64_t a) { return a <= (1u << 20) && !(a & (a - 1)); }
static int count_name(const char *n) { int c = 0; for (int j = 1; j < ns; j++) c += !strcmp(names[j], n); return c; }
static int isdig(char ch) { return ch >= '0' && ch <= '9'; }

static void ref(const char *kernel, uint64_t VA, ref_t *r) {
  memset(r, 0, sizeof *r);
  r->refuse = 1;
  uint64_t A[MAXS];
  size_t len = 0;
  for (int i = 0; i < ns; i++) A[i] = sec[i].addr;
  // layout: sections with an address keep it, the rest are appended (PROGBITS, then NOBITS) at max(align, 128)
  for (int i = 0; i < ns; i++) {
    tinynv_section_t *s = &sec[i];
    if (s->type != 1 && s->type != 8) continue;
    if (!pow2ok(s->align)) return;
    if (s->type == 1 && (s->off > FL || s->size > FL - s->off)) return;
    if (s->addr > BOUND || s->size > BOUND - s->addr) return;
    if (s->type == 1 && s->addr && s->addr + s->size > len) len = s->addr + s->size;
  }
  for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < ns; i++) {
      tinynv_section_t *s = &sec[i];
      if (pass == 0 ? s->type != 1 : !(s->type == 8 && s->size)) continue;
      if (s->addr) { if (pass == 1 && s->addr + s->size > len) len = s->addr + s->size; continue; }
      uint64_t al = s->align > 128 ? s->align : 128;
      len = (len + al - 1) / al * al;
      if (len + s->size > BOUND) return;
      A[i] = len;
      len += s->size;
    }
  for (int i = 0; i < ns; i++)
    for (int j = 0; j < ns; j++)
      if (i != j && isplaced(i) && isplaced(j) && sec[i].size && sec[j].size && A[i] < A[j] + sec[j].size &&
          A[j] < A[i] + sec[i].size)
        return;
  uint8_t *b = calloc(len ? len : 1, 1);
  FUZZ_CHECK(b);
  r->bytes = b;
  r->len = len;
  for (int i = 0; i < ns; i++) if (sec[i].type == 1 && sec[i].size) memcpy(b + A[i], file + sec[i].off, sec[i].size);

  // the kernel's code: exactly one section of that name, and a PROGBITS one
  char want[80];
  snprintf(want, sizeof want, ".text.%s", kernel);
  int ntext = 0, ttext = -1;
  for (int i = 0; i < ns; i++) if (!strcmp(names[i], want)) { ntext++; ttext = i; }
  if (ntext != 1 || sec[ttext].type != 1) return;
  r->text_off = A[ttext];

  // constant banks: decimal without leading zeros, at most six digits, then nothing or ".<kernel>"; each of this
  // kernel's banks (0 only with its name) bound by exactly one PROGBITS section, numbered below 8
  for (int i = 0; i < ns; i++) {
    const char *n = names[i];
    if (strncmp(n, ".nv.constant", 12) || !isdig(n[12])) continue;
    const char *e = n + 12;
    if (e[0] == '0' && isdig(e[1])) return;
    long bank = 0;
    int digits = 0;
    while (isdig(*e)) { if (++digits > 6) return; bank = bank * 10 + (*e++ - '0'); }
    if (*e && *e != '.') return;
    if (*e && strcmp(e + 1, kernel)) continue;
    if (bank == 0 && !*e) continue;
    if (bank >= 8 || sec[i].type != 1 || r->cb_used[bank]) return;
    r->cb_used[bank] = 1;
    r->cb_off[bank] = A[i];
    r->cb_size[bank] = sec[i].size;
  }

  // relocations
  uint8_t *written = calloc(len ? len : 1, 1);
  FUZZ_CHECK(written);
  for (int i = 0; i < ns; i++) {
    tinynv_section_t *s = &sec[i];
    if (s->type != 4 && s->type != 9) continue;
    int rela = s->type == 4;
    uint64_t ent = rela ? 24 : 16;
    if (s->size % ent) goto refuse;
    const char *pre = rela ? ".rela" : ".rel";
    const char *tn = strncmp(names[i], pre, strlen(pre)) ? NULL : names[i] + strlen(pre);
    int t = -1;
    if (s->info >= 1 && s->info < (uint32_t)ns) {
      t = (int)s->info;
      if (!tn || strcmp(names[t], tn)) goto refuse;
    } else {
      if (!tn || !*tn || count_name(tn) != 1) goto refuse;
      for (int j = 1; j < ns; j++) if (!strcmp(names[j], tn)) t = j;
    }
    if (s->link < 1 || s->link >= (uint32_t)ns || sec[s->link].type != 2) goto refuse;
    tinynv_section_t *sy = &sec[s->link];
    if (!isplaced(t) || !strcmp(names[t], ".eh_frame")) {
      if (count_name(names[t]) != 1) goto refuse;
      continue;
    }
    if (s->off > FL || s->size > FL - s->off || sy->off > FL || sy->size > FL - sy->off) goto refuse;
    for (uint64_t o = 0; o + ent <= s->size; o += ent) {
      const uint8_t *rp = file + s->off + o;
      uint64_t roff = rd64(rp), info = rd64(rp + 8);
      int64_t add = rela ? (int64_t)rd64(rp + 16) : 0;
      uint32_t sym = (uint32_t)(info >> 32), type = (uint32_t)info;
      if ((uint64_t)sym * 24 + 24 > sy->size) goto refuse;
      const uint8_t *sp = file + sy->off + (uint64_t)sym * 24;
      uint16_t shndx = (uint16_t)(sp[6] | sp[7] << 8);
      uint64_t val = rd64(sp + 8);
      int undefined = 0;
      if (shndx) {
        if (shndx >= ns || !isplaced(shndx) || val > sec[shndx].size) goto refuse;
      } else {
        if (sy->link >= (uint32_t)ns) goto refuse;
        tinynv_section_t *st = &sec[sy->link];
        uint32_t no = rd32(sp);
        if (st->off > FL || st->size > FL - st->off || no >= st->size) goto refuse;
        const char *nm = (const char *)file + st->off + no;
        if (!memchr(nm, 0, st->size - no) || (strcmp(nm, "vprintf") && strcmp(nm, "__assertfail"))) goto refuse;
        undefined = 1;
      }
      if (roff > sec[t].size || sec[t].size - roff < 8) goto refuse;
      if (type != 2 && type != 0x38 && type != 0x39) goto refuse;
      uint64_t at = A[t] + roff;
      int lo = type == 2 ? 0 : 4;
      for (int k = lo; k < 8; k++) { if (written[at + k]) goto refuse; written[at + k] = 1; }
      if (!rela) {   // REL: the addend is what is stored there, and only a 64-bit write can hold one
        if (type != 2) goto refuse;
        add = (int64_t)rd64(b + at);
      }
      uint64_t v = undefined ? (uint64_t)add : VA + A[shndx] + val + (uint64_t)add;
      if (type == 2) wr64(b + at, v);
      else wr32(b + at + 4, (uint32_t)(type == 0x39 ? v >> 32 : v));
    }
  }
  free(written);
  r->refuse = 0;
  return;
refuse:
  free(written);
}

// ---------------- the generator ----------------
// Names a compiler writes, and (ODD, one pick in eight) names it does not: a second .text.k, malformed or out-of-range
// banks. Rare rather than common, because each of them refuses the whole cubin and the inputs worth having are the
// ones that get as far as their relocations.
static const char *CN[] = {".text.j", ".nv.constant0.k", ".nv.constant0.j", ".nv.constant3", ".nv.constant3.k",
                           ".nv.global", ".nv.global.init", ".debug_frame", ".eh_frame", ".nv.info", ".nv.info.k",
                           ".nv.shared.k", ".nv.constant2.k", ".nv.constant0", ".nv.constant2", ".nv.constant4", ""};
static const char *ODD[] = {".text.k", ".nv.constant03", ".nv.constant9", ".nv.constant3x", ".nv.constant1000000.j",
                            ".nv.constant12345678"};
#define NCN (sizeof CN / sizeof *CN)
#define NODD (sizeof ODD / sizeof *ODD)
static const char *pick_name(void) { return P(8) ? ODD[R() % NODD] : CN[R() % NCN]; }
static const char STRS[] = "\0vprintf\0__assertfail\0foo\0g\0";

static void gen(void) {
  memset(sec, 0, sizeof sec);
  memset(names, 0, sizeof names);
  for (size_t i = 0; i < FL; i += 8) wr64(file + i, (xr() & 1) ? 0 : xr());
  ns = 1;   // the null section
  int nc = 1 + (int)(R() % 7);
  for (int i = 0; i < nc && ns < MAXS - 4; i++) {
    const char *n = i == 0 ? ".text.k" : pick_name();
    strcpy(names[ns], n);
    tinynv_section_t *s = &sec[ns];
    s->type = (!strncmp(n, ".nv.global", 10) && strcmp(n, ".nv.global.init")) || !strncmp(n, ".nv.shared", 10) ? 8
              : !strncmp(n, ".nv.info", 8)                                                               ? 0x70000000
                                                                                                         : 1;
    if (P(24)) s->type = (uint32_t[]){1, 8, 0x70000000, 3, 0}[R() % 5];
    s->size = P(10) ? 0 : (R() % 0x200) & ~3ull;
    if (P(20)) s->size = R() % 0x2000;
    s->off = 0x100 + (R() % 0x8000);
    s->align = P(15) ? 0 : 1ull << (R() % 9);
    if (P(200)) s->align = 3;
    if (P(300)) s->align = 1ull << 21;
    s->addr = P(12) ? ((R() % 0x40) * 0x40) : 0;
    // at the block bound, always across it: an accepted image there is 256 MiB, here and in the model, per input
    if (P(300)) { s->addr = BOUND - (R() % 0x100); s->size = 0x100 + R() % 0x100; }
    ns++;
  }
  int st = ns++, sst = ns++;
  strcpy(names[st], ".symtab");
  strcpy(names[sst], ".strtab");
  sec[st].type = 2;
  sec[st].off = 0xA000;
  sec[st].link = P(30) ? (uint32_t)(R() % (uint64_t)(ns + 2)) : (uint32_t)sst;
  int nsym = 1 + (int)(R() % 10);
  sec[st].size = 24ull * (uint64_t)nsym;
  if (P(40)) sec[st].size -= R() % 24;
  sec[sst].type = 3;
  sec[sst].off = 0xB000;
  sec[sst].size = 32;
  memcpy(file + 0xB000, STRS, sizeof STRS);
  memset(file + 0xA000, 0, 24);
  for (int k = 1; k < nsym; k++) {
    uint8_t *sp = file + 0xA000 + 24 * k;
    memset(sp, 0, 24);
    int und = P(8);
    uint16_t shndx = und ? 0 : (uint16_t)(1 + R() % (uint64_t)(st > 1 ? st - 1 : 1));
    if (P(40)) shndx = (uint16_t)(R() % (uint64_t)(ns + 3));
    if (P(100)) shndx = 0xfff1;
    uint32_t nm = (uint32_t[]){1, 1, 9, 9, 22, 26, 0, 40}[R() % 8];   // vprintf, __assertfail, others, past the table
    wr32(sp, nm);
    sp[4] = 1;
    sp[6] = (uint8_t)(shndx & 0xff);
    sp[7] = (uint8_t)(shndx >> 8);
    uint64_t val = shndx && shndx < ns ? (sec[shndx].size ? R() % (sec[shndx].size + 1) : 0) : R() % 64;
    if (P(20)) val = shndx < ns ? sec[shndx].size + (R() % 3) : R();
    if (P(50)) val = R();
    wr64(sp + 8, val);
    wr64(sp + 16, R() % 64);
  }
  int nr = (int)(R() % 4);
  for (int q = 0; q < nr && ns < MAXS; q++) {
    int t = 1 + (int)(R() % (uint64_t)(st - 1 > 0 ? st - 1 : 1));
    if (P(15)) t = (int)(R() % (uint64_t)ns);
    int rela = P(2);
    tinynv_section_t *s = &sec[ns];
    snprintf(names[ns], 64, "%s%s", rela ? ".rela" : ".rel", P(25) ? pick_name() : names[t]);
    s->type = rela ? 4 : 9;
    if (P(60)) s->type = rela ? 9 : 4;
    s->info = P(4) ? 0 : (uint32_t)t;
    if (P(25)) s->info = (uint32_t)(R() % (uint64_t)(ns + 2));
    if (P(100)) s->info = (uint32_t)R();
    s->link = (uint32_t)st;
    if (P(25)) s->link = (uint32_t)(R() % (uint64_t)(ns + 2));
    uint64_t ent = s->type == 4 ? 24 : 16;
    int nrec = 1 + (int)(R() % 6);
    s->off = 0xC000 + 0x400 * (uint64_t)q;
    s->size = ent * (uint64_t)nrec;
    if (P(30)) s->size += 1 + R() % (ent - 1);
    uint64_t tsz = sec[t].size;
    for (int k = 0; k < nrec; k++) {
      uint8_t *rp = file + s->off + ent * (uint64_t)k;
      uint64_t ro = tsz >= 8 ? (R() % (tsz - 7)) & ~(P(3) ? 0ull : 7ull) : 0;
      if (P(15)) ro = tsz - (R() % 12);
      if (P(60)) ro = R();
      uint32_t type = (uint32_t[]){2, 2, 0x38, 0x39, 2}[R() % 5];
      if (P(60)) type = (uint32_t)(R() % 0x40);
      uint32_t sym = (uint32_t)(R() % (uint64_t)(nsym + (P(20) ? 2 : 0)));
      wr64(rp, ro);
      wr64(rp + 8, (uint64_t)sym << 32 | type);
      if (ent == 24) wr64(rp + 16, P(3) ? 0 : (R() % 0x100) - 0x80);
    }
    ns++;
  }
  if (P(6) && ns > 3) {   // two sections of one name
    int a = 1 + (int)(R() % (uint64_t)(ns - 1)), c = 1 + (int)(R() % (uint64_t)(ns - 1));
    if (a != c) strcpy(names[a], names[c]);
  }
  if (P(8) && ns > 3) {   // the order of two sections
    int a = 1 + (int)(R() % (uint64_t)(ns - 1)), c = 1 + (int)(R() % (uint64_t)(ns - 1));
    tinynv_section_t x = sec[a];
    char nx[64];
    memcpy(nx, names[a], 64);
    sec[a] = sec[c];
    memcpy(names[a], names[c], 64);
    sec[c] = x;
    memcpy(names[c], nx, 64);
  }
  for (int i = 0; i < ns; i++) sec[i].sname = names[i];
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  in = data;
  in_n = size;
  in_at = 0;
  xs = 0x243F6A8885A308D3ull;
  for (size_t i = 0; i < size; i++) xs = (xs ^ data[i]) * 0x100000001b3ull;
  if (!xs) xs = 1;
  gen();
  tinynv_cubin_t c = {.img = file, .len = FL, .nsections = ns, .sections = sec};
  uint64_t VA = 0x7f0000000000ull + ((R() % 16) << 20);
  ref_t r;
  ref("k", VA, &r);
  tinynv_image_t im;
  int rc = tinynv_cubin_image(&c, "k", 1, &im);
  int relocated = !rc && !tinynv_image_relocate(&im, VA);
  // refused or not, as the model says (a refusal by relocate counts as a refusal)
  FUZZ_CHECK(relocated == !r.refuse);
  if (relocated) {
    FUZZ_CHECK(im.len == r.len);
    FUZZ_CHECK(!r.len || !memcmp(im.bytes, r.bytes, r.len));
    FUZZ_CHECK(im.text_off == r.text_off);
    for (int b = 0; b < 8; b++) {
      FUZZ_CHECK(im.constbuf[b].used == r.cb_used[b]);
      FUZZ_CHECK(!r.cb_used[b] || (im.constbuf[b].off == r.cb_off[b] && im.constbuf[b].size == r.cb_size[b]));
    }
    tinynv_image_t lay;   // the layout another kernel of the module is given: the same, with no bytes
    FUZZ_CHECK(!tinynv_cubin_image(&c, "k", 0, &lay));
    FUZZ_CHECK(lay.len == im.len && lay.text_off == im.text_off && !lay.bytes && !lay.nrelocs);
    FUZZ_CHECK(!memcmp(lay.constbuf, im.constbuf, sizeof lay.constbuf));
    tinynv_image_free(&lay);
  }
  if (!rc) tinynv_image_free(&im);
  free(r.bytes);
  return 0;
}
