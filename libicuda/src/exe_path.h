


// Kept from macuda 523fe40 cuda-shim/libtinynv/src/exe_path.h (audit verdict: keep; L9 is a caller fix: resolve at open,
// never in a handler). Unchanged below this line, except the layout's directory names: macuda's share/macuda and
// libexec/macuda are share/icuda and libexec/icuda here (feat/first-model).
#ifndef TINYNV_EXE_PATH_H
#define TINYNV_EXE_PATH_H


#if !defined(__APPLE__) && !defined(_DEFAULT_SOURCE) && !defined(_GNU_SOURCE) && !defined(_POSIX_C_SOURCE) && !defined(_XOPEN_SOURCE)
#error "exe_path.h: #define _DEFAULT_SOURCE before the first #include of this source file (glibc: readlink, PATH_MAX)"
#endif
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <stdint.h>
#endif


static inline int tinynv_exe_dir(char *out, size_t n) {
  char real[PATH_MAX];
#ifdef __APPLE__
  char raw[PATH_MAX];
  uint32_t sz = sizeof(raw);
  if (_NSGetExecutablePath(raw, &sz) || !realpath(raw, real)) return -1;
#else
  ssize_t k = readlink("/proc/self/exe", real, sizeof(real) - 1);
  if (k <= 0) return -1;
  real[k] = 0;
#endif
  char *s = strrchr(real, '/');
  if (!s) return -1;
  if (s == real) s[1] = 0; else *s = 0;
  return snprintf(out, n, "%s", real) < (int)n ? 0 : -1;
}


static inline int tinynv_exe_prefix(const char *exe_dir, char *out, size_t n) {
  if (snprintf(out, n, "%s", exe_dir) >= (int)n) return -1;
  size_t l = strlen(out), sl = strlen("/libexec/icuda");
  if (l > sl && !strcmp(out + l - sl, "/libexec/icuda")) { out[l - sl] = 0; return 0; }
  char *s = strrchr(out, '/');
  if (!s) return -1;
  if (s == out) s[1] = 0; else *s = 0;
  return 0;
}


static inline int tinynv_join(char *out, size_t n, const char *a, const char *b) {
  int k = snprintf(out, n, "%s%s", a, b);
  return k >= 0 && (size_t)k < n ? 0 : -1;
}

static inline int tinynv_is_exec(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode) && !access(p, X_OK); }
static inline int tinynv_is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static inline int tinynv_is_readable(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode) && !access(p, R_OK); }


static inline int tinynv_same_file(const char *a, const char *b) {
  struct stat x, y;
  return a && b && *a && *b && !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

#endif
