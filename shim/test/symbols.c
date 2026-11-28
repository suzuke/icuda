// New file (no macuda origin).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cuda_runtime_api.h>
#include "mock_tinynv.h"
#include "harness.h"
#include "fixture.h"


void **__cudaRegisterFatBinary(void *fat);
void __cudaRegisterFatBinaryEnd(void **h);
void __cudaUnregisterFatBinary(void **h);
void __cudaRegisterVar(void **h, char *hv, char *dv, const char *n, int ext, size_t s, int c, int g);

static char v16, v8_as_16, missing_v, unregistered, static_v16, static_bad;
static void **g_mod;
static void register_vars(void) {
  make_fatbin();
  g_mod = __cudaRegisterFatBinary(&g_wrap);
  __cudaRegisterVar(g_mod, &v16, (char *)"v16", "v16", 0, 16, 0, 0);
  __cudaRegisterVar(g_mod, &v8_as_16, (char *)"w8", "w8", 0, 16, 1, 0);
  __cudaRegisterVar(g_mod, &missing_v, (char *)"missing_v1", "missing_v1", 0, 4, 0, 0);
  __cudaRegisterVar(g_mod, &static_v16, (char *)"_ZL3v16", "_ZL3v16", 0, 16, 0, 0);
  __cudaRegisterVar(g_mod, &static_bad, (char *)"_ZL4v16", "_ZL4v16", 0, 16, 0, 0);
  __cudaRegisterFatBinaryEnd(g_mod);
}
static char g_said[4096];
static cudaError_t said(cudaError_t (*fn)(void)) {
  char path[] = "/tmp/icuda-symbols.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return cudaErrorUnknown;
  unlink(path);
  fflush(stderr);
  int saved = dup(2);
  dup2(fd, 2);
  cudaError_t e = fn();
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  lseek(fd, 0, SEEK_SET);
  ssize_t n = read(fd, g_said, sizeof g_said - 1);
  g_said[n > 0 ? n : 0] = 0;
  close(fd);
  return e;
}
static unsigned char g_src[32];
static cudaError_t wrapping_count(void) { return cudaMemcpyToSymbol(&v16, g_src, SIZE_MAX - 7, 8, cudaMemcpyHostToDevice); }
static cudaError_t wrapping_read(void) { return cudaMemcpyFromSymbol(g_src, &v16, SIZE_MAX - 7, 8, cudaMemcpyDeviceToHost); }
static int same16(const unsigned char *want) {
  unsigned char got[16];
  memset(got, 0xee, sizeof got);
  CHECK(cudaMemcpyFromSymbol(got, &v16, 16, 0, cudaMemcpyDeviceToHost) == cudaSuccess, "read the symbol back");
  return !memcmp(got, want, 16);
}

static int to_and_from(void) {
  register_vars();
  unsigned char a[16], b[4] = { 9, 9, 9, 9 }, want[16];
  for (int i = 0; i < 16; i++) a[i] = (unsigned char)(i + 1);
  CHECK(cudaMemcpyToSymbol(&v16, a, 16, 0, cudaMemcpyHostToDevice) == cudaSuccess, "write the whole symbol");
  CHECK(same16(a), "the whole symbol reads back");
  CHECK(cudaMemcpyToSymbol(&v16, b, 4, 12, cudaMemcpyDefault) == cudaSuccess, "write its last 4 bytes, kind Default");
  memcpy(want, a, 12); memcpy(want + 12, b, 4);
  CHECK(same16(want), "the offset write lands at the offset");
  unsigned char part[4] = { 0 };
  CHECK(cudaMemcpyFromSymbol(part, &v16, 4, 4, cudaMemcpyDefault) == cudaSuccess && !memcmp(part, a + 4, 4), "read 4 bytes at offset 4");
  CHECK(cudaMemcpyToSymbol(&v16, a, 0, 16, cudaMemcpyHostToDevice) == cudaSuccess, "an empty copy at the end is in bounds");
  return 0;
}
static int device_to_device(void) {
  setenv("TINYCUDART_D2D_KERNEL", "0", 1);
  register_vars();
  unsigned char a[16], want[16];
  for (int i = 0; i < 16; i++) a[i] = (unsigned char)(0x40 + i);
  void *d = NULL;
  CHECK(cudaMalloc(&d, 16) == cudaSuccess && cudaMemcpy(d, a, 16, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  CHECK(cudaMemcpyToSymbol(&v16, d, 16, 0, cudaMemcpyDeviceToDevice) == cudaSuccess, "device to symbol");
  CHECK(same16(a), "device source lands in the symbol");
  void *e = NULL;
  CHECK(cudaMalloc(&e, 16) == cudaSuccess, "setup");
  CHECK(cudaMemcpyFromSymbol(e, &v16, 16, 0, cudaMemcpyDefault) == cudaSuccess, "symbol to device, kind Default");
  memset(want, 0, sizeof want);
  CHECK(cudaMemcpy(want, e, 16, cudaMemcpyDeviceToHost) == cudaSuccess && !memcmp(want, a, 16), "the symbol lands in device memory");
  return 0;
}
static int bounds(void) {
  register_vars();
  unsigned char a[16] = { 0 }, big[32] = { 0 };
  memset(big, 0x55, sizeof big);
  CHECK(cudaMemcpyToSymbol(&v16, a, 16, 0, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  CHECK(cudaMemcpyToSymbol(&v16, big, 17, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "one byte too many");
  CHECK(cudaMemcpyToSymbol(&v16, big, 1, 16, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "one byte past the end");
  CHECK(cudaMemcpyToSymbol(&v16, big, 0, 17, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "an offset past the end");
  CHECK(cudaMemcpyToSymbol(&v16, big, 1, SIZE_MAX, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "a huge offset");
  CHECK(cudaMemcpyToSymbol(&v16, big, SIZE_MAX, 8, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "offset + count wraps");
  CHECK(cudaMemcpyFromSymbol(big, &v16, 9, 8, cudaMemcpyDeviceToHost) == cudaErrorInvalidValue && big[0] == 0x55, "a read past the end writes nothing");
  CHECK(said(wrapping_count) == cudaErrorInvalidValue && strstr(g_said, "do not fit the 16-byte symbol"),
        "offset 8 + count 2^64-8 wraps to 0: refused by the bounds check, not later (%s)", g_said);
  CHECK(said(wrapping_read) == cudaErrorInvalidValue && strstr(g_said, "do not fit the 16-byte symbol"),
        "the same for a read (%s)", g_said);
  CHECK(same16(a), "no refused write reached the symbol");
  (void)cudaGetLastError();
  return 0;
}
static int refusals(void) {
  register_vars();
  unsigned char a[16] = { 0 };
  void *d = NULL;
  CHECK(cudaMalloc(&d, 16) == cudaSuccess, "setup");
  CHECK(cudaMemcpyToSymbol(&unregistered, a, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "a host address that names no symbol");
  CHECK(cudaMemcpyToSymbol(NULL, a, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "NULL");
  CHECK(cudaMemcpyToSymbol(&v8_as_16, a, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "host and device disagree on the size");
  CHECK(cudaMemcpyToSymbol(&missing_v, a, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "not in the module");
  CHECK(cudaMemcpyToSymbol(&v16, a, 4, 0, cudaMemcpyDeviceToHost) == cudaErrorInvalidMemcpyDirection, "ToSymbol with DeviceToHost");
  CHECK(cudaMemcpyFromSymbol(a, &v16, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidMemcpyDirection, "FromSymbol with HostToDevice");
  CHECK(cudaMemcpyToSymbol(&v16, d, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "HostToDevice from device memory");
  CHECK(cudaMemcpyToSymbol(&v16, a, 4, 0, cudaMemcpyDeviceToDevice) == cudaErrorInvalidValue, "DeviceToDevice from host memory");
  CHECK(cudaMemcpyToSymbol(&v16, NULL, 4, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidValue, "no source");
  (void)cudaGetLastError();
  return 0;
}
static int internal_linkage(void) {
  register_vars();
  unsigned char a[16];
  for (int i = 0; i < 16; i++) a[i] = (unsigned char)(0x70 + i);
  CHECK(cudaMemcpyToSymbol(&static_v16, a, 16, 0, cudaMemcpyHostToDevice) == cudaSuccess, "a static variable, registered as _ZL3v16");
  CHECK(same16(a), "it is the device's v16");
  CHECK(cudaMemcpyToSymbol(&static_bad, a, 16, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "_ZL4v16 does not spell a name");
  (void)cudaGetLastError();
  return 0;
}
static int forgotten_on_unregister(void) {
  register_vars();
  unsigned char a[16] = { 0 };
  CHECK(cudaMemcpyToSymbol(&v16, a, 16, 0, cudaMemcpyHostToDevice) == cudaSuccess, "setup");
  __cudaUnregisterFatBinary(g_mod);
  int bad = mock_bad();
  CHECK(cudaMemcpyToSymbol(&v16, a, 16, 0, cudaMemcpyHostToDevice) == cudaErrorInvalidSymbol, "the symbol goes with its module");
  CHECK(mock_bad() == bad, "no lookup reached the unloaded module (%d driver misuses)", mock_bad() - bad);
  (void)cudaGetLastError();
  return 0;
}


static const shim_case_t cases[] = {
  { "to_and_from", "symbols", RED, to_and_from },
  { "device_to_device", "symbols", RED, device_to_device },
  { "bounds", "symbols", RED, bounds },
  { "refusals", "symbols", RED, refusals },
  { "internal_linkage", "symbols", RED, internal_linkage },
  { "forgotten_on_unregister", "symbols", RED, forgotten_on_unregister },
};
int main(int argc, char **argv) {
  return run_cases("symbols", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
