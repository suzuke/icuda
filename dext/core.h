#ifndef ICUDA_D0_CORE_H
#define ICUDA_D0_CORE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The adapter serializes every transition and holds the lock across hardware callbacks. */
enum d0_state { D0_READY, D0_OPEN, D0_STOPPING, D0_DEAD, D0_FAILED };
typedef struct { enum d0_state state; int terminating; int creating; uint64_t generation; } d0_core;
typedef struct { int (*disable_and_verify)(void *); int (*complete_dma)(void *); void *ctx; } d0_stop_ops;
void d0_init(d0_core *c);
int d0_open(d0_core *c);
void d0_created(d0_core *c, uint64_t generation);
int d0_terminate(d0_core *c);
int d0_stop(d0_core *c, uint64_t generation, const d0_stop_ops *ops);
int d0_is_current(const d0_core *c, uint64_t generation);
int d0_validate_call(const d0_core *c, uint64_t generation, uint64_t selector, uint32_t inputs, uint32_t outputs, int has_struct, int async);
int d0_bar_range(uint64_t size, uint64_t offset, uint64_t width);
#ifdef __cplusplus
}
#endif
#endif
