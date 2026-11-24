#ifndef TINYNV_TENSOR_UNLOCK_H
#define TINYNV_TENSOR_UNLOCK_H
// SPDX-License-Identifier: GPL-2.0-only
#include "gpu.h"

// The optional GA10x selector transaction runs during VBIOS boot after FWSEC.
// Any transaction which touches SEC2 leaves its V67 buffers in g->tensor and
// its booter image in g->flcn until cold reset or bus-master quiesce.
// TINYNV_TENSOR_UNLOCK=1 enables full-speed overrides; =0 clears their enable bits.
int tinynv_tensor_unlock(tinynv_gpu_t *g);
int tinynv_tensor_option_check(void);

// Call only after a successful cold reset or bus mastering has been disabled.
void tinynv_tensor_cleanup(tinynv_gpu_t *g);
#endif
