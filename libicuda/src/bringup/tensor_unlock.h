#ifndef TINYNV_TENSOR_UNLOCK_H
#define TINYNV_TENSOR_UNLOCK_H
// SPDX-License-Identifier: GPL-2.0-only
// From physicsdolphin/nv-uefi-unlocker
#include "gpu.h"


int tinynv_tensor_unlock(tinynv_gpu_t *g);
int tinynv_tensor_option_check(void);


void tinynv_tensor_cleanup(tinynv_gpu_t *g);
#endif
