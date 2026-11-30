// New file (no macuda origin).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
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
    at += (size_t)snprintf((char *)str + at, strsz - at, ".text.%s", dev[i]) + 1;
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

static char k1, k2, k3, k4;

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
static int sign_not_guessed(void) {
  const char *dev[] = { "_Z7k_clockPll", "_Z14timedReductionPKfPfPl" };
  void **h = load(dev, 2);
  reg(h, &k1, "_Z7k_clockPmm");
  reg(h, &k2, "_ZL14timedReductionPKfPfPm");
  __cudaRegisterFatBinaryEnd(h);
  REFUSED(&k1, "unsigned long on the host is not matched to long on the device");
  REFUSED(&k2, "nor for a static kernel");
  return 0;
}
static int static_exact_before_demangled(void) {
  const char *dev[] = { "_Z3k_sPx", "_Z3k_sPl" };
  void **h = load(dev, 2);
  reg(h, &k1, "_ZL3k_sPx");
  reg(h, &k2, "_ZL3k_sPl");
  __cudaRegisterFatBinaryEnd(h);
  LANDS(&k1, "_Z3k_sPx", "static k_s(long long *) by its _Z name, not by demangled name");
  LANDS(&k2, "_Z3k_sPl", "static k_s(long *) by its _Z name, not by demangled name");
  return 0;
}
static int two_matches_refused(void) {
  const char *dev[] = { "_Z3k_aPlx", "_Z3k_aPxl" };
  void **h = load(dev, 2);
  reg(h, &k1, "_Z3k_aPxx");
  __cudaRegisterFatBinaryEnd(h);
  REFUSED(&k1, "k_a(int64_t *, int64_t) against k_a(long *, long long) and k_a(long long *, long)");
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
  { "static_kernels", "names", GREEN, static_kernels },
  { "template_four_ways", "names", GREEN, template_four_ways },
  { "int64_keeps_sign", "names", GREEN, int64_keeps_sign },
  { "sign_not_guessed", "names", GREEN, sign_not_guessed },
  { "static_exact_before_demangled", "names", GREEN, static_exact_before_demangled },
  { "two_matches_refused", "names", GREEN, two_matches_refused },
  { "exact_still_first", "names", GREEN, exact_still_first },
};
int main(int argc, char **argv) {
  return run_cases("kernel_names", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
