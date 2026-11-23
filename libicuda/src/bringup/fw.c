// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/fw.c.
// Audit: docs/audit/C-bringup.md (fw.c: fix M8 L14).
// Port (phase 1b skeleton): moved onto icuda_pci.h per libicuda/docs/transport.md; audit findings are NOT fixed here.
// Lines the port had to touch that carry a finding say so with an "AUDIT <module>-<id>" marker
// (libicuda/docs/port-status.md). Macuda line numbers in markers and audits refer to the origin file.
// glibc declares realpath and readlink (src/exe_path.h) under -std=c11 only with this; the bsd headers need nothing
#ifndef _DEFAULT_SOURCE   // the Makefile passes it off macOS; this is for a build that compiles fw.c on its own
#define _DEFAULT_SOURCE
#endif
#include "fw.h"
#include "tinynv_internal.h"
#include "sha256.h"
#include "../exe_path.h"   // port: libicuda/src/exe_path.h, kept verbatim
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef TINYNV_FW_DEFAULT_DIR
#define TINYNV_FW_DEFAULT_DIR "" // no build-time root: then the environment has to say, because guessing is what bit us
#endif

static const char *fw_root_override;

void tinynv_fw_set_root(const char *dir) { fw_root_override = dir; }

// The release layout's firmware (exe_path.h): <prefix>/share/icuda/firmware for a program at <prefix>/bin/X, when it
// is a directory, else the build tree's. Looked up once per process; said on stderr only when it is not the build
// tree's, so a developer run stays quiet and a release says where its firmware came from.
static char fw_found[PATH_MAX];
static pthread_once_t fw_once = PTHREAD_ONCE_INIT;
static void fw_resolve(void) {
  char dir[PATH_MAX], pre[PATH_MAX], cand[sizeof(fw_found)];
  snprintf(fw_found, sizeof(fw_found), "%s", TINYNV_FW_DEFAULT_DIR);
  if (tinynv_exe_dir(dir, sizeof(dir)) || tinynv_exe_prefix(dir, pre, sizeof(pre))) return;
  if (tinynv_join(cand, sizeof(cand), pre, "/share/icuda/firmware")) return;
  if (!tinynv_is_dir(cand) || tinynv_same_file(cand, TINYNV_FW_DEFAULT_DIR)) return;
  memcpy(fw_found, cand, sizeof(fw_found));
  fprintf(stderr, "libtinynv: firmware from %s (relative to the executable; TINYNV_FW_DIR overrides it)\n", fw_found);
}

const char *tinynv_fw_root(void) {
  if (fw_root_override && *fw_root_override) return fw_root_override;
  const char *e = getenv("TINYNV_FW_DIR");
  if (e && *e) return e;
  pthread_once(&fw_once, fw_resolve);
  return fw_found;
}

int tinynv_fw_load(const char *chip_dir, const char *name, const char *sha256_hex, tinynv_blob_t *out) {
  char path[1024];
  const char *root = tinynv_fw_root();
  if (!*root) return tinynv_fail("no firmware directory is configured: set TINYNV_FW_DIR, or build with TINYNV_FW_DEFAULT_DIR");
  // audit L14: the hash is the version and the trust, so a load without one is refused rather than skipped
  if (!sha256_hex || strlen(sha256_hex) != 64) return tinynv_fail("firmware %s/%s has no pinned hash to check it against", chip_dir, name);
  int pn = snprintf(path, sizeof(path), "%s/nvidia/%s/gsp/%s", root, chip_dir, name);
  if (pn < 0 || (size_t)pn >= sizeof(path)) return tinynv_fail("the firmware path under %s is too long", root);
  FILE *f = fopen(path, "rb");
  if (!f) return tinynv_fail("firmware %s is missing (run toolchain/fetch-firmware.sh, then set TINYNV_FW_DIR to its --dest)", path);

  long n = -1;
  if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
  if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return tinynv_fail("firmware %s cannot be measured", path); }
  if (n == 0) { fclose(f); return tinynv_fail("firmware %s is empty", path); }
  if ((unsigned long)n > TINYNV_FW_FILE_MAX) {
    fclose(f);
    return tinynv_fail("firmware %s is %ld bytes, past the %llu MB any image here is", path, n, TINYNV_FW_FILE_MAX >> 20);
  }
  uint8_t *buf = malloc((size_t)n);
  if (!buf) { fclose(f); return tinynv_fail("out of memory for %ld bytes of firmware", n); }
  if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return tinynv_fail("firmware %s is short", path); }
  fclose(f);

  uint8_t digest[32];
  char hex[65];
  tinynv_sha256(buf, (size_t)n, digest);
  tinynv_sha256_hex(digest, hex);
  if (strcmp(hex, sha256_hex)) {
    free(buf);
    return tinynv_fail("firmware %s hashes to %s, not the pinned %s: refusing to run it", path, hex, sha256_hex);
  }
  *out = (tinynv_blob_t){.data = buf, .size = (size_t)n};
  return 0;
}

void tinynv_fw_free(tinynv_blob_t *b) {
  free(b->data);
  b->data = NULL;
  b->size = 0;
}

// little endian reads that stay inside the blob, because a truncated firmware file must be an error rather than a walk
// off the end of an allocation
static int rd(const tinynv_blob_t *b, uint64_t off, size_t width, uint64_t *out) {
  if (off > b->size || width > b->size - off) return -1;   // audit M8: off + width wrapped
  uint64_t v = 0;
  for (size_t i = 0; i < width; i++) v |= (uint64_t)b->data[off + i] << (i * 8);
  *out = v;
  return 0;
}

int tinynv_elf_section(const tinynv_blob_t *b, const char *name, const uint8_t **out, size_t *out_len) {
  if (!b->data || b->size < 64 || memcmp(b->data, "\x7f" "ELF", 4)) return tinynv_fail("firmware image is not an ELF");
  // audit M8: the class and byte order are checked, not assumed (a class that was not 2 was read as 32-bit)
  if (b->data[4] != 1 && b->data[4] != 2) return tinynv_fail("firmware image has ELF class %u", b->data[4]);
  if (b->data[5] != 1) return tinynv_fail("firmware image is not little-endian (ELF data %u)", b->data[5]);
  int is64 = b->data[4] == 2;
  uint64_t shoff, shentsize, shnum, shstrndx;
  if (rd(b, is64 ? 0x28 : 0x20, is64 ? 8 : 4, &shoff) || rd(b, is64 ? 0x3a : 0x2e, 2, &shentsize) ||
      rd(b, is64 ? 0x3c : 0x30, 2, &shnum) || rd(b, is64 ? 0x3e : 0x32, 2, &shstrndx))
    return tinynv_fail("firmware image has no readable ELF header");
  if (!shnum || shstrndx >= shnum) return tinynv_fail("firmware image has no section name table");
  // a section header must hold the fields read from it, and the table must lie inside the file: shnum and shentsize
  // are 16-bit, so their product cannot wrap, and shoff is checked before anything is added to it
  if (shentsize < (is64 ? 64u : 40u)) return tinynv_fail("firmware image's section headers are %llu bytes", (unsigned long long)shentsize);
  if (shoff > b->size || shnum * shentsize > b->size - shoff) return tinynv_fail("firmware image's section table is outside the file");

  const size_t o_name = 0, o_off = is64 ? 24 : 16, o_size = is64 ? 32 : 20;
  const size_t w = is64 ? 8 : 4;

  uint64_t strtab_off, strtab_size;
  if (rd(b, shoff + shstrndx * shentsize + o_off, w, &strtab_off) ||
      rd(b, shoff + shstrndx * shentsize + o_size, w, &strtab_size) || strtab_off > b->size ||
      strtab_size > b->size - strtab_off)
    return tinynv_fail("firmware image's section name table is outside the file");

  for (uint64_t i = 0; i < shnum; i++) {
    uint64_t nm, off, size;
    if (rd(b, shoff + i * shentsize + o_name, 4, &nm) || rd(b, shoff + i * shentsize + o_off, w, &off) ||
        rd(b, shoff + i * shentsize + o_size, w, &size))
      return tinynv_fail("firmware image's section table is outside the file");
    if (nm >= strtab_size) continue;
    const char *sname = (const char *)b->data + strtab_off + nm;
    size_t avail = (size_t)(strtab_size - nm);
    if (!memchr(sname, 0, avail) || strcmp(sname, name)) continue; // unterminated inside the table is not a match
    if (off > b->size || size > b->size - off) return tinynv_fail("firmware section %s runs past the end of the file", name);
    *out = b->data + off;
    *out_len = (size_t)size;
    return 0;
  }
  return tinynv_fail("firmware image has no section called %s", name);
}
