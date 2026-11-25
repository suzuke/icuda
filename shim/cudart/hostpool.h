// Origin: macuda cuda-shim/libtinycudart/hostpool.h @ 4dfe821.
// Port: names prefixed icudart_ and hidden (audit L14); otherwise as macuda.
#ifndef ICUDART_HOSTPOOL_H
#define ICUDART_HOSTPOOL_H
#include <stddef.h>
#include "tinynv.h"
typedef struct { size_t slabs, bytes_mapped, bytes_in_use, lifetime_allocs; } icudart_hostpool_stats_t;
__attribute__((visibility("hidden"))) int  icudart_hostpool_init(tinynv_device_t dev);

__attribute__((visibility("hidden"))) int  icudart_host_alloc(size_t n, void **out);
__attribute__((visibility("hidden"))) int  icudart_host_free(void *p);
__attribute__((visibility("hidden"))) int  icudart_host_owns(const void *p);
__attribute__((visibility("hidden"))) void icudart_hostpool_stats(icudart_hostpool_stats_t *s);
#endif
