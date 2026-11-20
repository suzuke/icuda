// shim/cudart/hostpool.c - pinned host memory pool for the cudart shim.
// Origin: macuda cuda-shim/libtinycudart/hostpool.c @ 4dfe821. Audit E/F row "libtinycudart/hostpool.c": fix (M8, L8).
// Port:
//   M8  a size within a page of SIZE_MAX wrapped to 0 in round_up and handed out an aliased block; every size is now
//       checked before it is rounded, and the slab size before the driver is asked for size + GRAN.
//   L8  calloc results are checked; a block list that cannot grow refuses the allocation instead of crashing.
//   L14 names prefixed icudart_ and hidden.
//
// Why a pool: over TinyGPU the dext keeps every DMA mapping until the socket closes and allows at most 128 per session,
// and each mapping is described in at most 32 physical segments. The driver therefore cannot release a host mapping
// mid-session (tinynv_host_free only drops the page list). A runtime that mapped and unmapped per cudaMallocHost /
// cudaFreeHost would exhaust the session after 128 *lifetime* allocations even with a handful live. So: take a few
// large slabs from the driver (64 MB each), carve them with a first-fit free list, coalesce on free, and never hand a
// slab back. Driver mappings are bounded by the number of slabs.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tinynv.h"
#include "hostpool.h"

#define SLAB_BYTES ((size_t)64 << 20)
#define MIN_SLAB   ((size_t)4 << 20)   // if the driver refuses 64 MB (segment cap), halve down to this before giving up
#define GRAN       ((size_t)4096)      // page granularity: DMA pages are 4 KB, and cudaMallocHost promises >= 256 B alignment
#define MAX_SLABS  96                  // hard ceiling on driver mappings this pool will ever hold (the dext allows 128/session)
// the largest request that rounds up to a page and still leaves room for the alignment slack new_slab asks for
#define MAX_REQUEST (SIZE_MAX / 2)

typedef struct block { size_t off, size; int used; struct block *next; } block_t;
typedef struct { unsigned char *raw, *base; size_t size; block_t *blocks; } slab_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static slab_t g_slabs[MAX_SLABS];
static int g_nslabs;
static tinynv_device_t g_dev;
static size_t g_in_use, g_lifetime_allocs, g_mapped;

// callers guarantee v <= MAX_REQUEST, so this cannot wrap
static size_t round_up(size_t v, size_t a) { return (v + a - 1) / a * a; }

// ask the driver for a mapping of at least `want` bytes; a refusal for size (the segment cap) is retried smaller
static slab_t *new_slab(size_t want) {
  if (g_nslabs >= MAX_SLABS || !g_dev) return NULL;
  size_t size = want > SLAB_BYTES ? want : SLAB_BYTES;   // want is already a multiple of GRAN
  block_t *first = calloc(1, sizeof(block_t));
  if (!first) return NULL;
  void *raw = NULL;
  for (;;) {
    tinynv_status_t s = tinynv_host_alloc(g_dev, size + GRAN, &raw);
    if (s == TINYNV_OK && raw) break;
    if (s != TINYNV_ERR_INVALID || size <= MIN_SLAB || want > size / 2) { free(first); return NULL; }
    size /= 2;
  }
  slab_t *sl = &g_slabs[g_nslabs++];
  sl->raw = raw;
  sl->base = (unsigned char *)round_up((uintptr_t)raw, GRAN);
  sl->size = size;
  sl->blocks = first;
  sl->blocks->size = size;
  g_mapped += size;
  return sl;
}

// -1: no block fits; -2: one fits but the list could not grow (out of host memory)
static int carve(slab_t *sl, size_t size, void **out) {
  for (block_t *b = sl->blocks; b; b = b->next) {
    if (b->used || b->size < size) continue;
    if (b->size > size) { // split: the remainder stays free after us
      block_t *rest = calloc(1, sizeof(block_t));
      if (!rest) return -2;
      rest->off = b->off + size; rest->size = b->size - size; rest->next = b->next;
      b->size = size; b->next = rest;
    }
    b->used = 1;
    *out = sl->base + b->off;
    return 0;
  }
  return -1;
}

int icudart_hostpool_init(tinynv_device_t dev) {
  pthread_mutex_lock(&g_lock);
  g_dev = dev;
  pthread_mutex_unlock(&g_lock);
  return 0;
}

int icudart_host_alloc(size_t n, void **out) {
  *out = NULL;
  if (!n) n = 1;
  if (n > MAX_REQUEST) return -1;   // M8: checked before rounding, so round_up cannot wrap
  size_t size = round_up(n, GRAN);
  pthread_mutex_lock(&g_lock);
  void *p = NULL;
  int rc = -1;
  for (int i = 0; i < g_nslabs && rc == -1; i++) rc = carve(&g_slabs[i], size, &p);
  if (rc == -1) { slab_t *sl = new_slab(size); if (sl) rc = carve(sl, size, &p); }
  if (rc == 0) { g_in_use += size; g_lifetime_allocs++; }
  pthread_mutex_unlock(&g_lock);
  *out = rc == 0 ? p : NULL;
  return rc == 0 ? 0 : -1;
}

int icudart_host_free(void *p) {
  if (!p) return 0;
  int rc = -1;
  pthread_mutex_lock(&g_lock);
  for (int i = 0; i < g_nslabs && rc; i++) {
    slab_t *sl = &g_slabs[i];
    if ((unsigned char *)p < sl->base || (unsigned char *)p >= sl->base + sl->size) continue;
    size_t off = (size_t)((unsigned char *)p - sl->base);
    for (block_t *prev = NULL, *b = sl->blocks; b; prev = b, b = b->next) {
      if (b->off != off || !b->used) continue;
      b->used = 0; g_in_use -= b->size; rc = 0;
      if (b->next && !b->next->used) { block_t *nx = b->next; b->size += nx->size; b->next = nx->next; free(nx); }
      if (prev && !prev->used) { prev->size += b->size; prev->next = b->next; free(b); }
      break;
    }
  }
  pthread_mutex_unlock(&g_lock);
  return rc;
}

int icudart_host_owns(const void *p) {
  pthread_mutex_lock(&g_lock);
  int owns = 0;
  for (int i = 0; i < g_nslabs && !owns; i++)
    owns = (const unsigned char *)p >= g_slabs[i].base && (const unsigned char *)p < g_slabs[i].base + g_slabs[i].size;
  pthread_mutex_unlock(&g_lock);
  return owns;
}

void icudart_hostpool_stats(icudart_hostpool_stats_t *s) {
  pthread_mutex_lock(&g_lock);
  s->slabs = (size_t)g_nslabs; s->bytes_mapped = g_mapped; s->bytes_in_use = g_in_use; s->lifetime_allocs = g_lifetime_allocs;
  pthread_mutex_unlock(&g_lock);
}
