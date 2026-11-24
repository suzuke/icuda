// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/cubin.h.


#ifndef TINYNV_CUBIN_H
#define TINYNV_CUBIN_H
#include <stddef.h>
#include <stdint.h>

#define TINYNV_MAX_PARAMS 128

typedef struct {


  char *name;
  uint64_t text_off, text_size;
  uint64_t const0_off, const0_size;
  uint32_t param_base;
  uint32_t param_size;
  uint32_t regs, static_smem, min_stack, max_threads;


  uint32_t explicit_cluster, cluster_dim[3], max_cluster_rank;


  uint32_t num_barriers;
  int nparams;
  struct { uint32_t offset, size; } params[TINYNV_MAX_PARAMS];
} tinynv_kernel_desc_t;


typedef struct {
  const char *sname;
  uint32_t name, type, link, info;
  uint64_t flags, addr, off, size, align, entsize;
} tinynv_section_t;

typedef struct {
  const uint8_t *img;
  size_t len;
  int nsections;
  tinynv_section_t *sections;
  uint32_t sm_arch;

  uint64_t const3_size;
  int ptx_version;
  int nkernels;
  tinynv_kernel_desc_t *kernels;
} tinynv_cubin_t;


#define TINYNV_MAX_CONSTBUFS 8


typedef struct { uint64_t at; uint64_t target; uint32_t type; int64_t addend; int undefined; } tinynv_reloc_t;

typedef struct {
  uint8_t *bytes;
  size_t len;
  uint64_t text_off;
  struct { uint64_t off, size; int used; } constbuf[TINYNV_MAX_CONSTBUFS];
  int nrelocs;
  tinynv_reloc_t *relocs;


  int unresolved;
} tinynv_image_t;


int tinynv_cubin_image(const tinynv_cubin_t *c, const char *kernel, int with_bytes, tinynv_image_t *out);

int tinynv_image_relocate(tinynv_image_t *im, uint64_t image_va);


int tinynv_cubin_global(const tinynv_cubin_t *c, const char *name, uint64_t *image_off, uint64_t *size);
void tinynv_image_free(tinynv_image_t *im);


#define TINYNV_CUBIN_IMAGE_MAX (256ull << 20)
int tinynv_cubin_parse(const void *data, size_t len, tinynv_cubin_t *out);
void tinynv_cubin_free(tinynv_cubin_t *c);

const uint8_t *tinynv_cubin_bytes(const tinynv_cubin_t *c, int i, uint64_t *size);
const tinynv_kernel_desc_t *tinynv_cubin_kernel(const tinynv_cubin_t *c, const char *name);


uint32_t tinynv_kernel_thread_limit(const tinynv_kernel_desc_t *d);

#endif
