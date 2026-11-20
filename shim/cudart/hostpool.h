// shim/cudart/hostpool.h - the pinned host pool's interface: a bounded number of driver mappings, carved for
// cudaMallocHost / cudaHostAlloc / cudaFreeHost.
// Origin: macuda cuda-shim/libtinycudart/hostpool.h @ 4dfe821. Audit E/F row "libtinycudart/hostpool.h": keep.
// Port: names prefixed icudart_ and hidden (audit L14); otherwise as macuda.
#ifndef ICUDART_HOSTPOOL_H
#define ICUDART_HOSTPOOL_H
#include <stddef.h>
#include "tinynv.h"
typedef struct { size_t slabs, bytes_mapped, bytes_in_use, lifetime_allocs; } icudart_hostpool_stats_t;
__attribute__((visibility("hidden"))) int  icudart_hostpool_init(tinynv_device_t dev);
// 0 on success; -1 = pinned memory unavailable (the caller reports cudaErrorMemoryAllocation)
__attribute__((visibility("hidden"))) int  icudart_host_alloc(size_t n, void **out);
__attribute__((visibility("hidden"))) int  icudart_host_free(void *p);         // 0 on success; -1 = not a pool block
__attribute__((visibility("hidden"))) int  icudart_host_owns(const void *p);   // 1 if p lies in a slab of this pool
__attribute__((visibility("hidden"))) void icudart_hostpool_stats(icudart_hostpool_stats_t *s);
#endif
