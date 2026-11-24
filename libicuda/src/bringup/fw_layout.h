// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/fw_layout.h.


#ifndef TINYNV_FW_LAYOUT_H
#define TINYNV_FW_LAYOUT_H

#define TINYNV_FW_VGA_WORKSPACE  0x20000ull
#define TINYNV_FW_PMU_RESERVED   0x1820000ull
#define TINYNV_FW_NONWPR_HEAP    0x220000ull
#define TINYNV_FW_HEAP_SIZE      0x8700000ull
#define TINYNV_FW_FRTS_SIZE      0x100000ull
#define TINYNV_FW_FRTS_FROM_END  0x1c00000ull


#define TINYNV_FW_IMAGE_BOUND    (64ull << 20)
#define TINYNV_FW_BOOTBIN_BOUND  (1ull << 20)


#define TINYNV_FW_CARVEOUT_ESTIMATE                                                                                \
  (TINYNV_FW_FRTS_FROM_END + TINYNV_FW_FRTS_SIZE + TINYNV_FW_BOOTBIN_BOUND + TINYNV_FW_IMAGE_BOUND +               \
   TINYNV_FW_HEAP_SIZE + (1ull << 20) + TINYNV_FW_NONWPR_HEAP + (8ull << 20))


#define TINYNV_FW_RESERVE_TOP    (256ull << 20)
_Static_assert(TINYNV_FW_CARVEOUT_ESTIMATE <= TINYNV_FW_RESERVE_TOP,
               "the sizes handed to the firmware outgrew the reservation: raise TINYNV_FW_RESERVE_TOP with them");

#endif
