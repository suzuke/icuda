// shim/include/icudart_compat.h - force-included into every host compile of a CUDA program built for iCuda
// (toolchain/tinycc, ICUDA_COMPAT_H): the CUDA 13 headers no longer declare the classic launch ABI that clang's host
// stubs call, so it is declared here, with the runtime's own signatures (shim/cudart/cudart.c).
// Origin: macuda cuda-shim/spike/tinycudart_compat.h @ 4dfe821. Not in the audit's file table ("Out of scope but a
// dependency", docs/build.md ICUDA_COMPAT_H); carried over unchanged apart from this header.
#pragma once
#include <cuda_runtime.h>
extern "C" {
  cudaError_t cudaConfigureCall(dim3 gridDim, dim3 blockDim, size_t sharedMem = 0, cudaStream_t stream = 0);
  cudaError_t cudaSetupArgument(const void* arg, size_t size, size_t offset);
  cudaError_t cudaLaunch(const void* func);
}
