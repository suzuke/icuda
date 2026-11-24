// Written for module D (D-H1, D-H2, D-M4, D-M7 in docs/audit/D-execution.md)
#include "cubin.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

const char *tinynv_last_error(void);

static uint8_t *slurp(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) { perror(path); exit(2); }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc(n > 0 ? (size_t)n : 1);
  if (!b || n <= 0 || fread(b, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: unreadable\n", path); exit(2); }
  fclose(f);
  *len = (size_t)n;
  return b;
}

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t g64(const uint8_t *p) { return g32(p) | (uint64_t)g32(p + 4) << 32; }
static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void p64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> 8 * i); }


static uint8_t *shdr(uint8_t *img, const char *name) {
  uint64_t shoff = g64(img + 0x28);
  uint16_t shent = g16(img + 0x3a), shnum = g16(img + 0x3c), shstrndx = g16(img + 0x3e);
  uint64_t stroff = g64(img + shoff + (uint64_t)shstrndx * shent + 0x18);
  for (int i = 0; i < shnum; i++) {
    uint8_t *h = img + shoff + (uint64_t)i * shent;
    if (!strcmp((const char *)img + stroff + g32(h), name)) return h;
  }
  fprintf(stderr, "fixture has no section %s\n", name);
  exit(2);
}


static uint8_t *guarded(const uint8_t *src, size_t len, int tail) {
  size_t pg = (size_t)getpagesize(), body = (len + pg - 1) / pg * pg;
  uint8_t *m = mmap(NULL, body + 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (m == MAP_FAILED) { perror("mmap"); _exit(2); }
  if (mprotect(m, pg, PROT_NONE) || mprotect(m + pg + body, pg, PROT_NONE)) { perror("mprotect"); _exit(2); }
  uint8_t *img = tail ? m + pg + body - len : m + pg;
  memcpy(img, src, len);
  return img;
}


static int globals(const tinynv_cubin_t *c, int have_len, size_t ilen, int verbose) {
  for (int s = 0; s < c->nsections; s++) {
    if (c->sections[s].type != 2) continue;
    const tinynv_section_t *st = &c->sections[s], *str = st->link < (uint32_t)c->nsections ? &c->sections[st->link] : NULL;
    for (uint64_t o = 0; str && o + 24 <= st->size; o += 24) {
      const uint8_t *sy = c->img + st->off + o;
      uint16_t shndx = g16(sy + 6);
      if ((sy[4] & 0xf) != 1 || !shndx || shndx >= c->nsections || g32(sy) >= str->size) continue;
      const char *nm = (const char *)c->img + str->off + g32(sy);
      if (!memchr(nm, 0, (size_t)(str->size - g32(sy)))) continue;
      uint64_t off, sz;
      if (tinynv_cubin_global(c, nm, &off, &sz)) {
        if (!have_len) continue;
        if (verbose) printf("    refused by the global lookup: %s\n", tinynv_last_error());
        return 1;
      }
      if (have_len && (off > ilen || sz > ilen - off)) {
        printf("    global '%s' handed out at %#llx + %llu, outside the %zu-byte module\n", nm, (unsigned long long)off,
               (unsigned long long)sz, ilen);
        return 11;
      }
    }
  }
  return 0;
}


static int consume(const uint8_t *src, size_t len, int verbose, int tail) {
  uint8_t *img = guarded(src, len, tail);
  tinynv_cubin_t c;
  if (tinynv_cubin_parse(img, len, &c)) {
    if (verbose) printf("    refused by the reader: %s\n", tinynv_last_error());
    return strcmp(tinynv_last_error(), "cubin: no kernels") ? 0 : 12;
  }
  globals(&c, 0, 0, 0);
  for (int k = 0; k < c.nkernels; k++) {
    tinynv_image_t im;
    if (tinynv_cubin_image(&c, c.kernels[k].name, 1, &im)) {
      if (verbose) printf("    refused by the image: %s\n", tinynv_last_error());
      tinynv_cubin_free(&c);
      return 0;
    }
    int rc = tinynv_image_relocate(&im, 0x7f0000000000ull);
    size_t ilen = im.len;
    tinynv_image_free(&im);
    if (rc) { if (verbose) printf("    refused by the relocation: %s\n", tinynv_last_error()); tinynv_cubin_free(&c); return 0; }
    int g = globals(&c, 1, ilen, verbose);
    if (g) { tinynv_cubin_free(&c); return g == 11 ? 11 : 0; }
  }
  if (verbose) printf("    accepted: %d kernels, sm_%u\n", c.nkernels, c.sm_arch);
  tinynv_cubin_free(&c);
  return 10;
}

static int in_child1(const uint8_t *img, size_t len, int verbose, int tail) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) { perror("fork"); exit(2); }
  if (!pid) { int rc = consume(img, len, verbose, tail); fflush(stdout); _exit(rc); }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) {}
  if (WIFSIGNALED(st)) return 1000 + WTERMSIG(st);
  return WEXITSTATUS(st);
}

static int in_child(const uint8_t *img, size_t len, int verbose) {
  int a = in_child1(img, len, verbose, 0), b = in_child1(img, len, verbose, 1);
  return a > b ? a : b;
}

static int arm(const char *name, uint8_t *b, size_t len) {
  if (!strcmp(name, "shent")) {

    p64(b + 0x28, len - 0x10);
    p16(b + 0x3a, 0x10);
    p16(b + 0x3c, 1);
    p16(b + 0x3e, 0);
  } else if (!strcmp(name, "offwrap")) {
    uint8_t *h = shdr(b, ".nv.info.kfat");
    p64(h + 0x18, 0ull - 0x20);
    p64(h + 0x20, 0x40);
  } else if (!strcmp(name, "nobits")) {
    uint8_t *h = shdr(b, ".nv.info.kfat");
    p32(h + 4, 8);
    p64(h + 0x18, 0x7ff000000000ull);
  } else if (!strcmp(name, "strwrap")) {
    uint8_t *h = shdr(b, ".shstrtab");
    uint64_t sz = g64(h + 0x20);
    p64(h + 0x18, 0ull - 0x40);
    p64(h + 0x20, sz + 0x80);
  } else if (!strcmp(name, "addrwrap")) {
    p64(shdr(b, ".text.kfat") + 0x10, 0ull - 0xc0);
  } else if (!strcmp(name, "relocwrap")) {
    p64(shdr(b, ".debug_frame") + 0x10, 0x100);
    uint8_t *rel = shdr(b, ".rel.debug_frame");
    p64(b + g64(rel + 0x18), 0ull - 0x104);
  } else if (!strcmp(name, "globalwrap")) {
    uint8_t *st = shdr(b, ".symtab");
    uint64_t off = g64(st + 0x18), n = g64(st + 0x20) / 24;
    uint8_t *sy = b + off + (n - 1) * 24;
    sy[4] = (uint8_t)((sy[4] & 0xf0) | 1);
    p64(sy + 8, 0ull - 0x10);
    p64(sy + 16, 0x20);
  } else if (!strcmp(name, "relaempty")) {

    uint8_t *rel = shdr(b, ".rel.debug_frame");
    uint8_t *shs = shdr(b, ".shstrtab");
    b[g64(shs + 0x18) + g32(rel) + 4] = 0;
    p32(rel + 0x2c, 0);
    uint8_t *r = b + g64(rel + 0x18);
    p64(r, 0ull - 8);
    p64(r + 8, (g64(r + 8) & ~0xffffffffull) | 2);
  } else if (!strcmp(name, "relinfo0") || !strcmp(name, "relinfofar") || !strcmp(name, "relinfoother")) {


    uint8_t *rel = shdr(b, ".rel.debug_frame");
    uint64_t so = g64(b + 0x28);
    uint16_t se = g16(b + 0x3a), shnum = g16(b + 0x3c);
    uint32_t other = (uint32_t)((uint64_t)(shdr(b, ".text.kfat") - b - so) / se);
    p32(rel + 0x2c, !strcmp(name, "relinfo0") ? 0 : !strcmp(name, "relinfofar") ? shnum : other);
  } else if (!strcmp(name, "globalnowhere")) {

    uint8_t *h = shdr(b, ".note.nv.tkinfo");
    p32(h + 4, 8);
    p64(h + 0x10, 16ull << 20);
    p64(h + 0x20, 0);
    uint8_t *st = shdr(b, ".symtab");
    uint64_t off = g64(st + 0x18), n = g64(st + 0x20) / 24;
    uint8_t *sy = b + off + (n - 1) * 24;
    sy[4] = (uint8_t)((sy[4] & 0xf0) | 1);
    uint16_t idx = 0;
    { uint64_t so = g64(b + 0x28); uint16_t se = g16(b + 0x3a); idx = (uint16_t)((uint64_t)(h - b - so) / se); }
    p16(sy + 6, idx);
    p64(sy + 8, 0);
    p64(sy + 16, 0);
  } else if (!strcmp(name, "kparam")) {
    uint8_t *h = shdr(b, ".nv.info.kfat");
    uint8_t *p = b + g64(h + 0x18), *end = p + g64(h + 0x20);
    int done = 0;
    while (p + 4 <= end) {
      uint16_t plen = p[0] == 4 ? g16(p + 2) : 0;
      if (p[1] == 0x17 && plen >= 12) { p16(p + 4 + 6, 0x10); done = 1; break; }
      p += 4 + plen;
    }
    if (!done) { fprintf(stderr, "fixture has no KPARAM_INFO record\n"); exit(2); }
  } else {
    fprintf(stderr, "unknown arm %s\n", name);
    exit(2);
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: %s ARM CUBIN | accept CUBIN... | accept-corpus FILE...\n", argv[0]); return 2; }
  int fails = 0, runs = 0, nomod = 0;


  int corpus = !strcmp(argv[1], "accept-corpus");
  if (corpus || !strcmp(argv[1], "accept")) {
    for (int i = 2; i < argc; i++) {
      size_t len;
      uint8_t *b = slurp(argv[i], &len);
      printf("  %s\n", argv[i]);
      int rc = in_child(b, len, 1);
      runs++;
      if (rc == 12 && corpus) { nomod++; free(b); continue; }
      if (rc != 10) { printf("  FAIL: %s does not load (child %s %d)\n", argv[i], rc >= 1000 ? "signal" : "status", rc >= 1000 ? rc - 1000 : rc); fails++; }
      free(b);
    }
    if (fails) printf("accept: %d of %d cubins failed\n", fails, runs);
    else printf("accept: all %d cubins parse, lay out and relocate (%d of them hold no kernels, refused as no module)\n",
                runs - nomod, nomod);
    if (runs == nomod && runs) { printf("  FAIL: accept: not one module in the corpus\n"); return 1; }
    return fails ? 1 : 0;
  }
  size_t len;
  uint8_t *b = slurp(argv[2], &len);
  {

    int rc = in_child(b, len, 0);
    if (rc != 10) { printf("  FAIL: the unmodified %s does not load (%d), so the arm is meaningless\n", argv[2], rc); return 1; }
  }
  arm(argv[1], b, len);
  int rc = in_child(b, len, 1);
  if (rc == 0) { printf("malformed %s: refused with a reason, no memory error\n", argv[1]); return 0; }
  if (rc >= 1000) printf("  FAIL: malformed %s: the consumer chain died with signal %d (%s)\n", argv[1], rc - 1000, strsignal(rc - 1000));
  else if (rc == 10) printf("  FAIL: malformed %s: accepted and consumed end to end\n", argv[1]);
  else if (rc == 11) printf("  FAIL: malformed %s: a global was handed out outside the module\n", argv[1]);
  else printf("  FAIL: malformed %s: the child exited %d\n", argv[1], rc);
  return 1;
}
