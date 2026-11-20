// shim/cudart/demangle.cpp - LLVM's Itanium demangler, for matching kernel names across the macOS-host / Linux-device
// seam (cudart.c canon). Apple's __cxa_demangle cannot parse the function-pointer template arguments (Xad...E) that
// ggml's dequantize kernels carry; LLVM's can, and it is the demangler clang itself uses. Returns a malloc'd string
// (free with free()), or NULL. The LLVM major is pinned by toolchain/pins.env (audit M14).
// Origin: macuda cuda-shim/libtinycudart/demangle.cpp @ 4dfe821. Audit E/F row "libtinycudart/demangle.cpp": keep.
#include <llvm/Demangle/Demangle.h>
#include <string_view>
extern "C" __attribute__((visibility("hidden"))) char *icudart_demangle(const char *mangled) {
  return llvm::itaniumDemangle(std::string_view(mangled));
}
