#include "core.h"
void d0_init(d0_core *c) { c->state = D0_READY; c->terminating = 0; c->creating = 0; c->generation = 0; }
int d0_open(d0_core *c) { if (c->state != D0_READY || c->terminating || c->creating || c->generation == UINT64_MAX) return -1; c->generation++; c->creating = 1; c->state = D0_OPEN; return 0; }
void d0_created(d0_core *c, uint64_t generation) { if (generation == c->generation) c->creating = 0; }
int d0_terminate(d0_core *c) {
  c->terminating = 1;
  if (c->state == D0_READY) c->state = D0_DEAD;
  return c->state == D0_FAILED ? -1 : 0;
}
int d0_stop(d0_core *c, uint64_t generation, const d0_stop_ops *o) {
  if (generation != c->generation || (c->state != D0_OPEN && c->state != D0_STOPPING)) return -1;
  c->state = D0_STOPPING;
  if (!o || !o->disable_and_verify || !o->complete_dma || o->disable_and_verify(o->ctx)) return -1;
  /* A partially failed completion cannot safely be repeated without per-map accounting. */
  if (o->complete_dma(o->ctx)) { c->state = D0_FAILED; return -1; }
  c->state = c->terminating ? D0_DEAD : D0_READY;
  return 0;
}
int d0_is_current(const d0_core *c, uint64_t generation) {
  return c && !c->terminating && c->state == D0_OPEN && generation == c->generation;
}
int d0_validate_call(const d0_core *c, uint64_t generation, uint64_t s, uint32_t in, uint32_t out, int st, int async) {
  return d0_is_current(c, generation) && s == 0 && in == 0 && out == 1 && !st && !async ? 0 : -1;
}
int d0_bar_range(uint64_t size, uint64_t off, uint64_t width) {
  return width && off <= size && width <= size - off && (off % width) == 0;
}
