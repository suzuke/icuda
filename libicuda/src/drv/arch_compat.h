// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/arch_compat.h.


#ifndef TINYNV_ARCH_COMPAT_H
#define TINYNV_ARCH_COMPAT_H
#include <stdint.h>


static inline uint32_t tinynv_arch_cc(uint32_t boot42_arch) {
  switch (boot42_arch) {
    case 0x17: return 86;
    case 0x19: return 89;
    case 0x1b: return 120;
    default: return 0;
  }
}


static inline int tinynv_arch_sm_fits(uint32_t cubin_sm, uint32_t card_cc) {
  if (!cubin_sm || !card_cc) return 0;
  return cubin_sm / 10 == card_cc / 10 && cubin_sm % 10 <= card_cc % 10;
}
#endif
