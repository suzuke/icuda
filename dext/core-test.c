#include "core.h"
#include <stdio.h>
#include <stdint.h>
static int n, fail, phase, disable_fails, complete_fails;
#define CHECK(x) do { n++; if (!(x)) { fail++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static int disable(void *p) { (void)p; CHECK(phase == 0); phase = 1; return disable_fails; }
static int complete(void *p) { (void)p; CHECK(phase == 1); phase = 2; return complete_fails; }
static int open_ready(d0_core *c) { int r = d0_open(c); if (!r) d0_created(c, c->generation); return r; }
int main(void) {
 d0_core c; d0_stop_ops ops = {disable, complete, 0}; d0_init(&c);
 CHECK(d0_validate_call(&c, c.generation, 0, 0, 1, 0, 0) != 0);
 CHECK(open_ready(&c) == 0); CHECK(open_ready(&c) != 0);
 CHECK(d0_validate_call(&c, c.generation, 0, 0, 1, 0, 0) == 0);
 CHECK(d0_validate_call(&c, c.generation, 1, 0, 1, 0, 0) != 0);
 CHECK(d0_validate_call(&c, c.generation, 0, 1, 1, 0, 0) != 0);
 CHECK(d0_validate_call(&c, c.generation, 0, 0, 0, 0, 0) != 0);
 CHECK(d0_validate_call(&c, c.generation, 0, 0, 1, 1, 0) != 0);
 CHECK(d0_validate_call(&c, c.generation, 0, 0, 1, 0, 1) != 0);
 CHECK(d0_bar_range(16, 12, 4)); CHECK(!d0_bar_range(16, 13, 4));
 CHECK(!d0_bar_range(16, UINT64_MAX, 4)); CHECK(!d0_bar_range(16, 0, 0));
 CHECK(!d0_bar_range(16, 2, 4)); CHECK(!d0_bar_range(16, 16, 4));
 disable_fails = 1; phase = 0; CHECK(d0_stop(&c, c.generation, &ops) != 0); CHECK(phase == 1); CHECK(c.state == D0_STOPPING); CHECK(open_ready(&c) != 0);
 CHECK(d0_terminate(&c) == 0); CHECK(d0_validate_call(&c, c.generation, 0, 0, 1, 0, 0) != 0);
 disable_fails = 0; phase = 0; CHECK(d0_stop(&c, c.generation, &ops) == 0); CHECK(phase == 2); CHECK(c.state == D0_DEAD); CHECK(open_ready(&c) != 0);
 d0_init(&c); CHECK(open_ready(&c) == 0); complete_fails = 1; phase = 0; CHECK(d0_stop(&c, c.generation, &ops) != 0); CHECK(c.state == D0_FAILED); CHECK(d0_stop(&c, c.generation, &ops) != 0); CHECK(open_ready(&c) != 0);
 complete_fails = 0; d0_init(&c); CHECK(open_ready(&c) == 0); phase = 0; CHECK(d0_stop(&c, c.generation, &ops) == 0); CHECK(c.state == D0_READY); CHECK(d0_terminate(&c) == 0); CHECK(c.state == D0_DEAD); CHECK(open_ready(&c) != 0);
 d0_init(&c); CHECK(open_ready(&c) == 0); uint64_t old = c.generation; phase = 0;
 CHECK(d0_stop(&c, old, &ops) == 0); CHECK(open_ready(&c) == 0); CHECK(c.generation != old);
 CHECK(!d0_is_current(&c, old)); CHECK(d0_is_current(&c, c.generation));
 CHECK(d0_validate_call(&c, old, 0, 0, 1, 0, 0) != 0); CHECK(d0_stop(&c, old, &ops) != 0); CHECK(c.state == D0_OPEN);
 phase = 0; CHECK(d0_stop(&c, c.generation, &ops) == 0);
 d0_init(&c); CHECK(d0_open(&c) == 0); uint64_t creating = c.generation; phase = 0;
 CHECK(d0_stop(&c, creating, &ops) == 0); CHECK(d0_open(&c) != 0);
 d0_created(&c, creating + 1); CHECK(d0_open(&c) != 0);
 d0_created(&c, creating); CHECK(open_ready(&c) == 0); phase = 0; CHECK(d0_stop(&c, c.generation, &ops) == 0);
 c.generation = UINT64_MAX; CHECK(open_ready(&c) != 0); CHECK(c.state == D0_READY);
 printf("d0-core: %d checks run, %d failed\n", n, fail); return fail != 0;
}
