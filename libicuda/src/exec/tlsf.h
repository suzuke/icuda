// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/tlsf.h.


#ifndef TINYNV_TLSF_H
#define TINYNV_TLSF_H
#include <stdint.h>

#define TINYNV_TLSF_FAIL ((uint64_t)-1)

typedef struct tinynv_tlsf tinynv_tlsf_t;

tinynv_tlsf_t *tinynv_tlsf_new(uint64_t size, uint64_t base);
void tinynv_tlsf_free_all(tinynv_tlsf_t *a);
uint64_t tinynv_tlsf_alloc(tinynv_tlsf_t *a, uint64_t req_size, uint64_t align);


int tinynv_tlsf_release(tinynv_tlsf_t *a, uint64_t addr);


uint64_t tinynv_tlsf_block_size(const tinynv_tlsf_t *a, uint64_t addr);


uint64_t tinynv_tlsf_used(const tinynv_tlsf_t *a);
uint64_t tinynv_tlsf_size(const tinynv_tlsf_t *a);

#endif
