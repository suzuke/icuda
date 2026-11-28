// New file (no macuda origin).
#include <string.h>
#include <cuda_runtime_api.h>
#include "harness.h"


static int every_enumerator(void) {
  int n = 0;
#define E(name, value) \
  n++; \
  CHECK((int)(name) == (value), "%s is %d in the header, %d as compiled", #name, (value), (int)(name)); \
  CHECK(!strcmp(cudaGetErrorName(name), #name), "%s (%d) is named \"%s\"", #name, (value), cudaGetErrorName(name)); \
  CHECK(strcmp(cudaGetErrorString(name), "unrecognized error code"), "%s (%d) has no string", #name, (value));
#include "error_names.inc"
#undef E
  CHECK(n == 134, "the CUDA 13.0 header has 134 cudaError enumerators, read %d", n);
  return 0;
}
static int unrecognized(void) {
  const int codes[] = { -1, 10, 11, 1000, 9999, 10001, 0x7fffffff };
  for (unsigned i = 0; i < sizeof codes / sizeof codes[0]; i++)
    CHECK(!strcmp(cudaGetErrorName((cudaError_t)codes[i]), "unrecognized error code"), "%d is \"%s\"", codes[i], cudaGetErrorName((cudaError_t)codes[i]));
  for (unsigned i = 0; i < sizeof codes / sizeof codes[0]; i++)
    CHECK(!strcmp(cudaGetErrorString((cudaError_t)codes[i]), "unrecognized error code"), "%d reads \"%s\"", codes[i], cudaGetErrorString((cudaError_t)codes[i]));
  return 0;
}


static const shim_case_t cases[] = {
  { "every_enumerator", "names", RED, every_enumerator },
  { "unrecognized", "names", RED, unrecognized },
};
int main(int argc, char **argv) {
  return run_cases("error_names", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
