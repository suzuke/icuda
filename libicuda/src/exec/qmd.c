// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/qmd.c.


#include "qmd.h"
#include "tinynv_internal.h"
#include <stdlib.h>
#include <string.h>


#define BOTH8(name) {TINYNV_QMD_BOTH_##name##_0, TINYNV_QMD_BOTH_##name##_1, TINYNV_QMD_BOTH_##name##_2, \
                     TINYNV_QMD_BOTH_##name##_3, TINYNV_QMD_BOTH_##name##_4, TINYNV_QMD_BOTH_##name##_5, \
                     TINYNV_QMD_BOTH_##name##_6, TINYNV_QMD_BOTH_##name##_7}
#define BOTH2(a, b) {TINYNV_QMD_BOTH_##a, TINYNV_QMD_BOTH_##b}

typedef uint16_t field_t[2];
typedef field_t pair_t[2];

static const pair_t cb_lo[TINYNV_QMD_CONSTBUFS]    = BOTH8(CONSTANT_BUFFER_ADDR_LOWER_SHIFTED6);
static const pair_t cb_hi[TINYNV_QMD_CONSTBUFS]    = BOTH8(CONSTANT_BUFFER_ADDR_UPPER_SHIFTED6);
static const pair_t cb_size[TINYNV_QMD_CONSTBUFS]  = BOTH8(CONSTANT_BUFFER_SIZE_SHIFTED4);
static const pair_t cb_valid[TINYNV_QMD_CONSTBUFS] = BOTH8(CONSTANT_BUFFER_VALID);

static const pair_t rel_size[TINYNV_QMD_RELEASES]    = BOTH2(RELEASE_STRUCTURE_SIZE_0, RELEASE_STRUCTURE_SIZE_1);
static const pair_t rel_enable[TINYNV_QMD_RELEASES]  = BOTH2(RELEASE0_ENABLE, RELEASE1_ENABLE);
static const pair_t rel_addr_lo[TINYNV_QMD_RELEASES] = BOTH2(RELEASE_SEMAPHORE0_ADDR_LOWER, RELEASE_SEMAPHORE1_ADDR_LOWER);
static const pair_t rel_addr_hi[TINYNV_QMD_RELEASES] = BOTH2(RELEASE_SEMAPHORE0_ADDR_UPPER, RELEASE_SEMAPHORE1_ADDR_UPPER);
static const pair_t rel_pay_lo[TINYNV_QMD_RELEASES]  = BOTH2(RELEASE_SEMAPHORE0_PAYLOAD_LOWER, RELEASE_SEMAPHORE1_PAYLOAD_LOWER);
static const pair_t rel_pay_hi[TINYNV_QMD_RELEASES]  = BOTH2(RELEASE_SEMAPHORE0_PAYLOAD_UPPER, RELEASE_SEMAPHORE1_PAYLOAD_UPPER);

static const pair_t prog_lo     = TINYNV_QMD_BOTH_PROGRAM_ADDRESS_LOWER_SHIFTED4;
static const pair_t prog_hi     = TINYNV_QMD_BOTH_PROGRAM_ADDRESS_UPPER_SHIFTED4;
static const pair_t prefetch_lo = TINYNV_QMD_BOTH_PROGRAM_PREFETCH_ADDR_LOWER_SHIFTED;
static const pair_t prefetch_hi = TINYNV_QMD_BOTH_PROGRAM_PREFETCH_ADDR_UPPER_SHIFTED;


static const pair_t rel_pay64[TINYNV_QMD_RELEASES] = {
  {{0, 0}, {TINYNV_QMD_V3_RELEASE0_PAYLOAD64B_LO, TINYNV_QMD_V3_RELEASE0_PAYLOAD64B_HI}},
  {{0, 0}, {TINYNV_QMD_V3_RELEASE1_PAYLOAD64B_LO, TINYNV_QMD_V3_RELEASE1_PAYLOAD64B_HI}}};
static const pair_t grid_f[3]  = {TINYNV_QMD_BOTH_GRID_WIDTH, TINYNV_QMD_BOTH_GRID_HEIGHT, TINYNV_QMD_BOTH_GRID_DEPTH};
static const pair_t block_f[3] = {TINYNV_QMD_BOTH_CTA_THREAD_DIMENSION0, TINYNV_QMD_BOTH_CTA_THREAD_DIMENSION1,
                                  TINYNV_QMD_BOTH_CTA_THREAD_DIMENSION2};
static const pair_t dep_ptr = TINYNV_QMD_BOTH_DEPENDENT_QMD0_POINTER;
static const pair_t dep_enable = TINYNV_QMD_BOTH_DEPENDENT_QMD0_ENABLE;


static uint32_t sh_prog(const tinynv_qmd_t *q)  { return q->v3 ? 0 : 4; }
static uint32_t sh_cbuf(const tinynv_qmd_t *q)  { return q->v3 ? 0 : 6; }
static uint32_t sh_shmem(const tinynv_qmd_t *q) { return q->v3 ? 0 : 7; }
static uint32_t sh_slm(const tinynv_qmd_t *q)   { return q->v3 ? 0 : 4; }

static uint64_t field_mask(uint32_t lo, uint32_t hi) {
  uint32_t w = hi - lo + 1;
  return w >= 64 ? ~0ull : ((1ull << w) - 1);
}


static int field_ok(uint32_t lo, uint32_t hi, uint32_t bytes) { return lo <= hi && hi < bytes * 8 && hi - lo + 1 + lo % 8 <= 64; }

uint64_t tinynv_qmd_get(const tinynv_qmd_t *q, uint32_t lo, uint32_t hi) {
  if (!field_ok(lo, hi, q->v3 ? TINYNV_QMD_V3_BYTES : TINYNV_QMD_BYTES)) return 0;
  uint64_t num = 0;
  for (uint32_t i = lo / 8; i <= hi / 8; i++) num |= (uint64_t)q->b[i] << (8 * (i - lo / 8));
  return (num >> (lo % 8)) & field_mask(lo, hi);
}

int tinynv_qmd_set(tinynv_qmd_t *q, uint32_t lo, uint32_t hi, uint64_t v) {
  uint32_t bytes = q->v3 ? TINYNV_QMD_V3_BYTES : TINYNV_QMD_BYTES;
  if (!field_ok(lo, hi, bytes))
    return tinynv_fail("descriptor field [%u,%u] is not inside the %u byte block, or spans more than 64 bits", lo, hi, bytes);
  uint64_t mask = field_mask(lo, hi);
  if (v & ~mask) return tinynv_fail("%#llx does not fit the %u bit descriptor field at %u", (unsigned long long)v, hi - lo + 1, lo);

  uint64_t num = 0;
  for (uint32_t i = lo / 8; i <= hi / 8; i++) num |= (uint64_t)q->b[i] << (8 * (i - lo / 8));
  num = (num & ~(mask << (lo % 8))) | (v << (lo % 8));
  for (uint32_t i = lo / 8; i <= hi / 8; i++) q->b[i] = (uint8_t)(num >> (8 * (i - lo / 8)));


  for (uint32_t bit = lo; bit <= hi; bit++) {
    uint8_t m = (uint8_t)(1u << (bit % 8));
    if (q->claimed[bit / 8] & m) q->overlaps++;
    q->claimed[bit / 8] |= m;
  }
  return 0;
}


#define SETP(q, p, v) do { if (tinynv_qmd_set((q), (p)[(q)->v3][0], (p)[(q)->v3][1], (v))) return -1; } while (0)
#define GETP(q, p) tinynv_qmd_get((q), (p)[(q)->v3][0], (p)[(q)->v3][1])
#define SETB(q, name, v) do { \
    static const pair_t p_ = TINYNV_QMD_BOTH_##name; \
    if (!(TINYNV_QMD_BOTH_##name##_V3_ABSENT && (q)->v3)) SETP((q), p_, (v)); \
  } while (0)


static int set_addr(tinynv_qmd_t *q, const pair_t lo, const pair_t hi, uint64_t addr) {
  SETP(q, lo, (uint32_t)addr);
  SETP(q, hi, addr >> 32);
  return 0;
}

uint32_t tinynv_sass_version(uint32_t sm_version) { return ((sm_version & 0xf00) >> 4) | (sm_version & 0xf); }

int tinynv_qmd_program(tinynv_qmd_t *q, const tinynv_qmd_program_t *p) {


  static const uint32_t offered[] = {32 * 1024, 64 * 1024, TINYNV_SMEM_MAX_PER_BLOCK};
  uint32_t smem_cfg = 0, max_cfg = 0x1a;
  for (size_t i = 0; i < sizeof(offered) / sizeof(*offered); i++)
    if (offered[i] >= p->shmem) { smem_cfg = offered[i] / 4096 + 1; break; }


  static const uint32_t beyond[] = {132 * 1024, 164 * 1024, 196 * 1024, TINYNV_SMEM_MAX_CARVEOUT};
  if (!smem_cfg) {
    const char *ask = getenv("TINYNV_SMEM_CEILING_KB");
    uint64_t permitted = ask ? strtoull(ask, NULL, 0) * 1024 : 0;
    uint64_t ceiling = 0;
    for (size_t i = 0; i < sizeof(beyond) / sizeof(*beyond); i++)
      if (beyond[i] >= p->shmem && beyond[i] <= permitted) { ceiling = beyond[i]; break; }
    if (ceiling) {
      uint64_t cfg = ceiling / 4096 + 1;
      static const pair_t maxcfg = TINYNV_QMD_BOTH_MAX_SM_CONFIG_SHARED_MEM_SIZE;
      uint64_t most = (1ull << (maxcfg[q->v3][1] - maxcfg[q->v3][0] + 1)) - 1;
      if (cfg > most)
        return tinynv_fail("a %llu byte carveout needs configuration %llu and the descriptor's field holds %llu",
                           (unsigned long long)ceiling, (unsigned long long)cfg, (unsigned long long)most);
      (void)0;
      smem_cfg = (uint32_t)cfg;
      max_cfg = (uint32_t)cfg;
    }
  }
  if (!smem_cfg)


    return tinynv_fail("the kernel wants %u bytes of shared memory and this card's largest carveout is %u; measured on "
                       "a GB202, anything above that is accepted into the descriptor and then never scheduled",
                       p->shmem, (unsigned)TINYNV_SMEM_MAX_PER_BLOCK);

  SETB(q, QMD_MAJOR_VERSION, q->v3 ? TINYNV_QMD_V3_VERSION : TINYNV_QMD_VERSION);
  SETB(q, QMD_TYPE, TINYNV_QMDV_QMD_TYPE_GRID_CTA);
  SETB(q, REGISTER_COUNT, p->regs);
  SETB(q, SHARED_MEMORY_SIZE_SHIFTED7, p->shmem >> sh_shmem(q));
  SETB(q, SHADER_LOCAL_MEMORY_HIGH_SIZE_SHIFTED4, p->slm_per_thread >> sh_slm(q));
  SETB(q, QMD_GROUP_ID, 0x3f);


  int inv_all = p->invalidate == TINYNV_QMD_INVALIDATE_ALL, inv_cb0 = p->invalidate != TINYNV_QMD_INVALIDATE_NONE;
  SETB(q, INVALIDATE_TEXTURE_HEADER_CACHE, inv_all);
  SETB(q, INVALIDATE_TEXTURE_SAMPLER_CACHE, inv_all);
  SETB(q, INVALIDATE_TEXTURE_DATA_CACHE, inv_all);
  SETB(q, INVALIDATE_SHADER_DATA_CACHE, inv_all);
  SETB(q, API_VISIBLE_CALL_LIMIT, 1);
  SETB(q, SAMPLER_INDEX, 1);


  SETB(q, BARRIER_COUNT, p->barriers ? p->barriers : 1);
  if (tinynv_qmd_membar(q, p->membar)) return -1;
  SETB(q, CONSTANT_BUFFER_INVALIDATE_0, inv_cb0);
  SETB(q, MIN_SM_CONFIG_SHARED_MEM_SIZE, smem_cfg);
  SETB(q, TARGET_SM_CONFIG_SHARED_MEM_SIZE, smem_cfg);
  SETB(q, MAX_SM_CONFIG_SHARED_MEM_SIZE, max_cfg);
  SETB(q, PROGRAM_PREFETCH_SIZE, p->prog_size >> 8 < 0x1ff ? p->prog_size >> 8 : 0x1ff);
  SETB(q, SASS_VERSION, p->sass_version);


  if (q->v3) {
    static const pair_t caching = {{0, 0},
      {TINYNV_QMD_V3_SM_GLOBAL_CACHING_ENABLE_LO, TINYNV_QMD_V3_SM_GLOBAL_CACHING_ENABLE_HI}};
    SETP(q, caching, 1);
  }

  for (int i = 0; i < TINYNV_QMD_CONSTBUFS; i++) {
    if (!p->constbuf_used[i]) continue;


    // The unit is NVIDIA's: Kepler's CONSTANT_BUFFER_SIZE is 17 bits of
    // raw bytes (cla0c0qmd.h:207, open-gpu-kernel-modules 81fe4fb), and from Ampere on the field is SHIFTED4 and 13
    // bits reaching the same 128 KiB - 13 bits x 16 = 17 bits of bytes (clc6c0qmd.h:222, clcec0qmd.h:267,
    // tinygrad 084d89582) - so the shift is in the name and the width both, AND clc6c0 is the Ampere class: the unit
    // holds at both of pair_t's positions, which settles the question the port had left for upstream.
    uint64_t units = ((uint64_t)p->constbuf_size[i] + 15) >> 4;
    uint64_t maxu = field_mask(cb_size[i][q->v3][0], cb_size[i][q->v3][1]);
    if (units > maxu)
      return tinynv_fail("constant bank %d is %u bytes, %llu units of 16, and the descriptor's size field holds at "
                         "most %llu units (%llu bytes)", i, p->constbuf_size[i], (unsigned long long)units,
                         (unsigned long long)maxu, (unsigned long long)maxu << 4);
    SETP(q, cb_size[i], units);
    SETP(q, cb_valid[i], 1);
  }
  return 0;
}

int tinynv_qmd_membar(tinynv_qmd_t *q, int membar) {
  uint64_t v = membar == TINYNV_QMD_MEMBAR_GPU ? TINYNV_QMDV_CWD_MEMBAR_TYPE_L1_MEMBAR
             : membar == TINYNV_QMD_MEMBAR_NONE ? TINYNV_QMDV_CWD_MEMBAR_TYPE_L1_NONE
                                                : TINYNV_QMDV_CWD_MEMBAR_TYPE_L1_SYSMEMBAR;
  SETB(q, CWD_MEMBAR_TYPE, v);
  return 0;
}

int tinynv_qmd_launch(tinynv_qmd_t *q, const tinynv_qmd_launch_t *l) {
  for (int i = 0; i < 3; i++) {
    SETP(q, grid_f[i], l->grid[i]);
    SETP(q, block_f[i], l->block[i]);
  }

  if (set_addr(q, prog_lo, prog_hi, l->program_addr >> sh_prog(q))) return -1;
  if (set_addr(q, prefetch_lo, prefetch_hi, l->program_addr >> 8)) return -1;
  for (int i = 0; i < TINYNV_QMD_CONSTBUFS; i++)
    if (l->constbuf_set[i] && set_addr(q, cb_lo[i], cb_hi[i], l->constbuf_addr[i] >> sh_cbuf(q))) return -1;
  return 0;
}

int tinynv_qmd_release(tinynv_qmd_t *q, uint64_t addr, uint64_t payload, int timestamp) {
  int slot = -1;
  for (int i = 0; i < TINYNV_QMD_RELEASES; i++)
    if (!GETP(q, rel_enable[i])) { slot = i; break; }
  if (slot < 0) return -1;
  if (set_addr(q, rel_addr_lo[slot], rel_addr_hi[slot], addr)) return -1;
  if (set_addr(q, rel_pay_lo[slot], rel_pay_hi[slot], payload)) return -1;
  SETP(q, rel_enable[slot], 1);


  if (q->v3) SETP(q, rel_pay64[slot], 1);

  SETP(q, rel_size[slot], timestamp ? TINYNV_QMDV_RELEASE_STRUCTURE_SIZE_SEMAPHORE_FOUR_WORDS
                                    : TINYNV_QMDV_RELEASE_STRUCTURE_SIZE_SEMAPHORE_TWO_WORDS);
  return slot;
}

int tinynv_qmd_release_clear(tinynv_qmd_t *q) {
  for (int i = 0; i < TINYNV_QMD_RELEASES; i++) {
    SETP(q, rel_enable[i], 0);
    if (set_addr(q, rel_addr_lo[i], rel_addr_hi[i], 0) || set_addr(q, rel_pay_lo[i], rel_pay_hi[i], 0)) return -1;
    SETP(q, rel_size[i], TINYNV_QMDV_RELEASE_STRUCTURE_SIZE_SEMAPHORE_TWO_WORDS);
    if (q->v3) SETP(q, rel_pay64[i], 0);
  }
  return 0;
}


int tinynv_qmd_link_check(const tinynv_qmd_t *q, int releases, uint64_t want_payload, uint64_t next_va,
                          const char **why) {
#define NO(msg) do { if (why) *why = (msg); return -1; } while (0)
  int has = GETP(q, rel_enable[0]) != 0;
  if (!releases) {


    if (has) NO("it releases a value where the chain it is in was built to release nothing");
  } else {
    if (!has) NO("it releases nothing, so the timeline never reaches it");
    uint64_t payload = GETP(q, rel_pay_lo[0]) | GETP(q, rel_pay_hi[0]) << 32;
    if (payload != want_payload) NO("it releases the wrong value, so the timeline is not a sequence");
  }
  uint64_t enabled = GETP(q, dep_enable);
  uint64_t next = GETP(q, dep_ptr);
  if (next_va) {
    if (!enabled) NO("it does not schedule the launch after it, so the two may run together");
    if (next != next_va >> 8) NO("it schedules the wrong descriptor");
  } else if (enabled) {
    NO("the last link still schedules something, which the chain does not own");
  }
  return 0;
#undef NO
}

int tinynv_qmd_chain(tinynv_qmd_t *prev, uint64_t next_qmd_addr, int prefetch) {


  if (next_qmd_addr >> 40)
    return tinynv_fail("a descriptor at %#llx cannot be chained to: the pointer reaches 1 TB and no further",
                       (unsigned long long)next_qmd_addr);
  SETB(prev, DEPENDENT_QMD0_POINTER, next_qmd_addr >> 8);
  SETB(prev, DEPENDENT_QMD0_ACTION, TINYNV_QMDV_DEPENDENT_QMD0_ACTION_QMD_SCHEDULE);


  SETB(prev, DEPENDENT_QMD0_PREFETCH, prefetch ? 1 : 0);
  SETB(prev, DEPENDENT_QMD0_ENABLE, 1);
  return 0;
}

uint32_t tinynv_qmd_cbuf0(uint32_t *out, uint32_t cap, int v3, uint64_t shared_window, uint64_t local_window,
                          const uint32_t grid[3], const uint32_t block[3]) {
  if (cap < (v3 ? TINYNV_QMD_V3_CBUF0_MIN_DWORDS : TINYNV_QMD_CBUF0_MIN_DWORDS)) return 0;
  memset(out, 0, (size_t)cap * 4);
  if (v3) {


    out[6] = (uint32_t)shared_window;
    out[7] = (uint32_t)(shared_window >> 32);
    out[8] = (uint32_t)local_window;
    out[9] = (uint32_t)(local_window >> 32);
    out[10] = 0xfffdc0;
    out[11] = 0;
  } else {
    out[188] = (uint32_t)shared_window;
    out[189] = (uint32_t)(shared_window >> 32);
    out[190] = (uint32_t)local_window;
    out[191] = (uint32_t)(local_window >> 32);
    out[223] = 0xfffdc0;
  }


  uint32_t nctaid = v3 ? TINYNV_QMD_V3_CBUF0_NCTAID : TINYNV_CBUF0_NCTAID;
  uint32_t ntid   = v3 ? TINYNV_QMD_V3_CBUF0_NTID   : TINYNV_CBUF0_NTID;
  if (grid) for (int i = 0; i < 3; i++) out[nctaid + i] = grid[i];
  if (block) for (int i = 0; i < 3; i++) out[ntid + i] = block[i];
  return cap;
}
