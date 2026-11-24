// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/qmd.h.


#ifndef TINYNV_QMD_H
#define TINYNV_QMD_H
#include <stdint.h>
#include "nv_regs.h"

#define TINYNV_QMD_CONSTBUFS 8

#define TINYNV_QMD_SLOT_BYTES ((TINYNV_QMD_BYTES + 0xff) & ~0xff)
#define TINYNV_QMD_RELEASES 2


#define TINYNV_SMEM_MAX_PER_BLOCK (100 * 1024)


#define TINYNV_SMEM_MAX_CARVEOUT (228 * 1024)

#define TINYNV_QMD_CBUF0_MIN_DWORDS 224


// From the oracle, and confirmed against descriptors captured off a 3060.
#define TINYNV_QMD_V3_CBUF0_MIN_DWORDS 12


#define TINYNV_CBUF0_NTID 216
#define TINYNV_CBUF0_NCTAID 220


#define TINYNV_QMD_V3_CBUF0_NTID 0
#define TINYNV_QMD_V3_CBUF0_NCTAID 3

typedef struct {
  uint8_t b[TINYNV_QMD_BYTES];


  uint8_t claimed[TINYNV_QMD_BYTES];
  uint32_t overlaps;


  uint8_t v3;
} tinynv_qmd_t;


#define TINYNV_QMD_F(name) TINYNV_QMD_##name##_LO, TINYNV_QMD_##name##_HI

int tinynv_qmd_set(tinynv_qmd_t *q, uint32_t lo, uint32_t hi, uint64_t v);
uint64_t tinynv_qmd_get(const tinynv_qmd_t *q, uint32_t lo, uint32_t hi);


typedef struct {
  uint32_t regs;
  uint32_t shmem;
  uint32_t slm_per_thread;
  uint32_t prog_size;
  uint32_t sass_version;
  uint32_t barriers;
  uint32_t constbuf_size[TINYNV_QMD_CONSTBUFS];
  int constbuf_used[TINYNV_QMD_CONSTBUFS];


  int membar;
  int invalidate;
} tinynv_qmd_program_t;
enum { TINYNV_QMD_MEMBAR_SYS = 0, TINYNV_QMD_MEMBAR_GPU = 1, TINYNV_QMD_MEMBAR_NONE = 2 };
enum { TINYNV_QMD_INVALIDATE_ALL = 0, TINYNV_QMD_INVALIDATE_CB0 = 1, TINYNV_QMD_INVALIDATE_NONE = 2 };


typedef struct {
  uint32_t grid[3], block[3];
  uint64_t program_addr;
  uint64_t constbuf_addr[TINYNV_QMD_CONSTBUFS];
  int constbuf_set[TINYNV_QMD_CONSTBUFS];
} tinynv_qmd_launch_t;

uint32_t tinynv_sass_version(uint32_t sm_version);

int tinynv_qmd_program(tinynv_qmd_t *q, const tinynv_qmd_program_t *p);
int tinynv_qmd_launch(tinynv_qmd_t *q, const tinynv_qmd_launch_t *l);


int tinynv_qmd_release(tinynv_qmd_t *q, uint64_t addr, uint64_t payload, int timestamp);


int tinynv_qmd_release_clear(tinynv_qmd_t *q);


int tinynv_qmd_membar(tinynv_qmd_t *q, int membar);


int tinynv_qmd_link_check(const tinynv_qmd_t *q, int releases, uint64_t want_payload, uint64_t next_va,
                          const char **why);


int tinynv_qmd_chain(tinynv_qmd_t *prev, uint64_t next_qmd_addr, int prefetch);


uint32_t tinynv_qmd_cbuf0(uint32_t *out, uint32_t cap, int v3, uint64_t shared_window, uint64_t local_window,
                          const uint32_t grid[3], const uint32_t block[3]);

#endif
