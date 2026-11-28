// New file (no macuda origin).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cuda_runtime_api.h>
#include "mock_tinynv.h"
#include "harness.h"


void **__cudaRegisterFatBinary(void *fat);
void __cudaRegisterFatBinaryEnd(void **h);
void __cudaUnregisterFatBinary(void **h);
void __cudaRegisterFunction(void **h, const char *hostFun, char *devFun, const char *name, int tl, void *a, void *b, void *c, void *d, int *e);
cudaError_t cudaConfigureCall(dim3 grid, dim3 block, size_t sh, cudaStream_t s);
cudaError_t cudaSetupArgument(const void *arg, size_t size, size_t offset);
cudaError_t cudaLaunch(const void *func);


static unsigned char g_img[8192];
static struct { int magic, version; const void *data; void *filename; } g_w;
static void **load(const char *const *dev, int n) {
  unsigned char *f = g_img, *e = f + 16, *elf = e + 64;
  size_t strsz = 1;
  for (int i = 0; i < n; i++) strsz += 6 + strlen(dev[i]) + 1;
  uint16_t shnum = (uint16_t)(n + 2);
  size_t stroff = 64, shoff = (stroff + strsz + 7) & ~(size_t)7, elf_len = shoff + (size_t)shnum * 64;
  if (16 + 64 + elf_len > sizeof g_img) abort();
  memset(g_img, 0, sizeof g_img);
  uint32_t u32; uint16_t u16; uint64_t u64;
  u32 = 0xBA55ED50u; memcpy(f, &u32, 4); u16 = 1; memcpy(f + 4, &u16, 2); u16 = 16; memcpy(f + 6, &u16, 2); u64 = 64 + elf_len; memcpy(f + 8, &u64, 8);
  u16 = 2; memcpy(e, &u16, 2); u32 = 64; memcpy(e + 4, &u32, 4); u64 = elf_len; memcpy(e + 8, &u64, 8); u32 = 120; memcpy(e + 28, &u32, 4);
  memcpy(elf, "\x7f" "ELF", 4); elf[4] = 2; elf[5] = 1; elf[6] = 1; elf[7] = 0x33;
  u32 = 120; memcpy(elf + 0x30, &u32, 4); u16 = 64; memcpy(elf + 0x34, &u16, 2);
  u64 = shoff; memcpy(elf + 0x28, &u64, 8); u16 = 64; memcpy(elf + 0x3a, &u16, 2); memcpy(elf + 0x3c, &shnum, 2);
  u16 = 1; memcpy(elf + 0x3e, &u16, 2);
  unsigned char *sh = elf + shoff, *str = elf + stroff;
  u32 = 3; memcpy(sh + 64 + 4, &u32, 4); u64 = stroff; memcpy(sh + 64 + 24, &u64, 8); u64 = strsz; memcpy(sh + 64 + 32, &u64, 8);
  size_t at = 1;
  for (int i = 0; i < n; i++) {
    unsigned char *s = sh + (size_t)(i + 2) * 64;
    u32 = (uint32_t)at; memcpy(s, &u32, 4); u32 = 1; memcpy(s + 4, &u32, 4);
    at += (size_t)sprintf((char *)str + at, ".text.%s", dev[i]) + 1;
  }
  g_w.magic = 0x466243b1; g_w.version = 1; g_w.data = g_img;
  return __cudaRegisterFatBinary(&g_w);
}
static void reg(void **h, const void *fn, const char *name) { __cudaRegisterFunction(h, fn, (char *)name, name, -1, 0, 0, 0, 0, 0); }

static dim3 D3(unsigned x) { dim3 d; d.x = x; d.y = 1; d.z = 1; return d; }
static cudaError_t launch(const void *fn) {
  uint64_t arg = 0;
  cudaError_t e = cudaConfigureCall(D3(1), D3(32), 0, 0);
  if (!e) e = cudaSetupArgument(&arg, 8, 0);
  cudaError_t l = cudaLaunch(fn);
  return e ? e : l;
}
static const char *launched(const void *fn) {
  static char name[128];
  int before = mock_nrec();
  if (launch(fn) != cudaSuccess) return "(refused)";
  for (int i = mock_nrec(); i-- > before;) {
    mock_rec_t r = mock_rec(i);
    if (r.kind == MOCK_LAUNCH) { snprintf(name, sizeof name, "%s", r.name); return name; }
  }
  return "(no launch)";
}
#define LANDS(fn, dev, what) do { const char *got_ = launched(fn); CHECK(!strcmp(got_, dev), "%s: launched %s, want %s", what, got_, dev); } while (0)
#define REFUSED(fn, what) do { int n_ = mock_count(MOCK_LAUNCH, 0); CHECK(launch(fn) == cudaErrorInvalidDeviceFunction && mock_count(MOCK_LAUNCH, 0) == n_, "%s: refused, nothing launched", what); } while (0)

static char g_said[8192];
static void **said_load(const char *const *dev, int n, const char *const *host, const void *const *fns, int m) {
  char path[] = "/tmp/icuda-kernel-names.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) abort();
  unlink(path);
  fflush(stderr);
  int saved = dup(2);
  dup2(fd, 2);
  void **h = load(dev, n);
  for (int i = 0; i < m; i++) reg(h, fns[i], host[i]);
  __cudaRegisterFatBinaryEnd(h);
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  lseek(fd, 0, SEEK_SET);
  ssize_t r = read(fd, g_said, sizeof g_said - 1);
  g_said[r > 0 ? r : 0] = 0;
  close(fd);
  return h;
}


static char k1, k2, k3, k4, k5, k6;

static int clock_t_param(void) {
  const char *dev[] = { "_Z7k_clockPll", "_Z3sumPli", "_Z8kernel_APll" };
  void **h = load(dev, 3);
  reg(h, &k1, "_Z7k_clockPmm");
  reg(h, &k2, "_Z3sumPmi");
  reg(h, &k3, "_Z8kernel_APmm");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z7k_clockPll", "clock_t pointer and value (host unsigned long, device long)");
  LANDS(&k2, "_Z3sumPli", "simpleHyperQ's sum");
  LANDS(&k3, "_Z8kernel_APll", "simpleHyperQ's kernel_A");
  return 0;
}
static int clock_t_static(void) {
  const char *dev[] = { "_Z14timedReductionPKfPfPl" };
  void **h = load(dev, 1);
  reg(h, &k1, "_ZL14timedReductionPKfPfPm");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z14timedReductionPKfPfPl", "the clock sample's internal-linkage kernel");
  return 0;
}
static int static_kernels(void) {
  const char *dev[] = { "_Z7acc_f32PKfS0_Pfll", "_Z3fooPf", "_Z3barPKfPm" };
  void **h = load(dev, 3);
  reg(h, &k1, "_ZL7acc_f32PKfS0_Pfxx");
  reg(h, &k2, "_ZL3fooPf");
  reg(h, &k3, "_ZL3barPKfPy");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z7acc_f32PKfS0_Pfll", "ggml's static acc_f32 with int64_t arguments");
  LANDS(&k2, "_Z3fooPf", "a static kernel by its _Z name");
  LANDS(&k3, "_Z3barPKfPm", "a static kernel with a uint64_t pointer");
  return 0;
}
static int clock_t_template_value(void) {
  const char *dev[] = { "_Z5k_tplIlTnT_Ll7EEvPS0_", "_Z5k_tplIlTnT_Ll5EEvPS0_" };
  void **h = load(dev, 2);
  reg(h, &k1, "_Z5k_tplImTnT_Lm7EEvPS0_");
  reg(h, &k2, "_Z5k_tplIxTnT_Lx5EEvPS0_");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z5k_tplIlTnT_Ll7EEvPS0_", "k_tpl<clock_t, 7>");
  LANDS(&k2, "_Z5k_tplIlTnT_Ll5EEvPS0_", "k_tpl<int64_t, 5>");
  return 0;
}
static int template_four_ways(void) {
  const char *dev[] = { "_Z5k_tplIlEvPT_", "_Z5k_tplImEvPT_" };
  void **h = load(dev, 2);
  reg(h, &k1, "_Z5k_tplIlEvPT_");
  reg(h, &k2, "_Z5k_tplImEvPT_");
  reg(h, &k3, "_Z5k_tplIxEvPT_");
  reg(h, &k4, "_Z5k_tplIyEvPT_");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z5k_tplIlEvPT_", "k_tpl<long>");
  LANDS(&k2, "_Z5k_tplImEvPT_", "k_tpl<size_t>");
  LANDS(&k3, "_Z5k_tplIlEvPT_", "k_tpl<int64_t>, the same device kernel as k_tpl<long>");
  LANDS(&k4, "_Z5k_tplImEvPT_", "k_tpl<uint64_t>, the same device kernel as k_tpl<size_t>");
  return 0;
}
static int int64_keeps_sign(void) {
  const char *dev[] = { "_Z3k_wPl", "_Z3k_wPm", "_Z3k_vPl", "_Z3k_vPm" };
  void **h = load(dev, 4);
  reg(h, &k1, "_Z3k_wPx");
  reg(h, &k2, "_Z3k_wPy");
  reg(h, &k3, "_Z3k_vPl");
  reg(h, &k4, "_Z3k_vPm");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z3k_wPl", "k_w(int64_t *)");
  LANDS(&k2, "_Z3k_wPm", "k_w(uint64_t *)");
  LANDS(&k3, "_Z3k_vPl", "k_v(long *)");
  LANDS(&k4, "_Z3k_vPm", "k_v(unsigned long *)");
  return 0;
}
static int sign_ambiguous_refused(void) {
  const char *dev[] = { "_Z4k_llPl", "_Z4k_llPx" };
  const char *host[] = { "_Z4k_llPx", "_Z4k_llPm" };
  const void *fns[] = { &k1, &k2 };
  said_load(dev, 2, host, fns, 2);
  LANDS(&k1, "_Z4k_llPx", "k_ll(long long *)");
  REFUSED(&k2, "k_ll(clock_t *) has two candidates with unsigned long read as long");
  CHECK(strstr(g_said, "_Z4k_llPm") && strstr(g_said, "_Z4k_llPl") && strstr(g_said, "_Z4k_llPx"), "the log names the kernel and both candidates:\n%s", g_said);
  return 0;
}
static int identifier_digits(void) {
  const char *dev[] = { "_Z4k3ulPl", "_Z3k3lPl", "_Z2k7ILl3EEvPm" };
  void **h = load(dev, 3);
  reg(h, &k1, "_Z4k3ulPm");
  reg(h, &k2, "_Z2k7ILm3EEvPm");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z4k3ulPl", "k3ul(clock_t *): the ul of k3ul is part of the name, not a literal suffix");
  LANDS(&k2, "_Z2k7ILl3EEvPm", "k7<(clock_t)3>(unsigned long *): the literal 3ul read as 3l");
  return 0;
}
static int unsigned_long_long_not_loose(void) {
  const char *dev[] = { "_Z3k_uPl", "_Z5k_tplIlTnT_Ll9EEvPS0_", "_Z2k8ILl3EEvPl" };
  void **h = load(dev, 3);
  reg(h, &k1, "_Z3k_uPy");
  reg(h, &k2, "_Z5k_tplIyTnT_Ly9EEvPS0_");
  reg(h, &k3, "_Z2k8ILy3EEvPl");
  __cudaRegisterFatBinaryEnd(h);
  REFUSED(&k1, "unsigned long long is not read as long");
  REFUSED(&k2, "nor in a template argument");
  REFUSED(&k3, "nor is the literal 3ull read as 3l");
  return 0;
}
static int size_mismatch_refused(void) {
  const char *dev[] = { "_Z6k_wintPj", "_Z6k_fastPl", "_Z6k_modePj", "_Z6k_usecPl", "_Z5k_i32Pl", "_Z5k_dblPe" };
  void **h = load(dev, 6);
  reg(h, &k1, "_Z6k_wintPi");
  reg(h, &k2, "_Z6k_fastPs");
  reg(h, &k3, "_Z6k_modePt");
  reg(h, &k4, "_Z6k_usecPi");
  reg(h, &k5, "_Z5k_i32Pm");
  reg(h, &k6, "_Z5k_dblPd");
  __cudaRegisterFatBinaryEnd(h);
  REFUSED(&k1, "wint_t: int on the host, unsigned int on the device");
  REFUSED(&k2, "int_fast16_t: short on the host, long on the device");
  REFUSED(&k3, "mode_t: unsigned short on the host, unsigned int on the device");
  REFUSED(&k4, "suseconds_t: int on the host, long on the device");
  CHECK(!strcmp(launched(&k5), "_Z5k_i32Pl"), "control: unsigned long to long still matches");
  REFUSED(&k6, "double is not long double");
  return 0;
}
static int exact_still_first(void) {
  const char *dev[] = { "_Z3k_xPl", "_Z3k_xPm", "_Z3k_xPx", "_Z3k_xPy" };
  void **h = load(dev, 4);
  reg(h, &k1, "_Z3k_xPl");
  reg(h, &k2, "_Z3k_xPm");
  reg(h, &k3, "_Z3k_xPx");
  reg(h, &k4, "_Z3k_xPy");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z3k_xPl", "long");
  LANDS(&k2, "_Z3k_xPm", "unsigned long");
  LANDS(&k3, "_Z3k_xPx", "long long");
  LANDS(&k4, "_Z3k_xPy", "unsigned long long");
  return 0;
}

static const shim_case_t cases[] = {
  { "clock_t_param", "names", RED, clock_t_param },
  { "clock_t_static", "names", RED, clock_t_static },
  { "static_kernels", "names", GREEN, static_kernels },
  { "clock_t_template_value", "names", RED, clock_t_template_value },
  { "template_four_ways", "names", GREEN, template_four_ways },
  { "int64_keeps_sign", "names", GREEN, int64_keeps_sign },
  { "sign_ambiguous_refused", "names", RED, sign_ambiguous_refused },
  { "identifier_digits", "names", RED, identifier_digits },
  { "unsigned_long_long_not_loose", "names", GREEN, unsigned_long_long_not_loose },
  { "size_mismatch_refused", "names", RED, size_mismatch_refused },
  { "exact_still_first", "names", GREEN, exact_still_first },
};
int main(int argc, char **argv) {
  return run_cases("kernel_names", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
