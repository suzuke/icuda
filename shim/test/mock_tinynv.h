// shim/test/mock_tinynv.h - what the shim's tests read back from the recording driver (mock_tinynv.c). New file.
#ifndef MOCK_TINYNV_H
#define MOCK_TINYNV_H
#include <stddef.h>
#include "tinynv.h"
enum { MOCK_LAUNCH = 1, MOCK_LAUNCH_RECORDED, MOCK_H2D, MOCK_D2H, MOCK_D2D, MOCK_SET, MOCK_SYNC, MOCK_GRAPH_LAUNCH };
typedef struct {
  int kind;
  tinynv_stream_t stream;
  char name[128];
  unsigned g[3], b[3], dyn;
  size_t n;                    // bytes copied, or the launch's parameter length
  void *dst; const void *src;
  unsigned char params[64];    // the first 64 bytes of a launch's parameters
} mock_rec_t;
int mock_nrec(void);
mock_rec_t mock_rec(int i);
int mock_count(int kind, int from);   // records of a kind from index `from` on; kind < 0: every record but syncs
int mock_bad(void);                   // calls refused for an unknown handle or a pointer on the wrong side
int mock_init_calls(void);
int mock_module_loads(void);
int mock_event_destroys(void);
int mock_stream_is_legacy(tinynv_stream_t s);
int mock_any_recording(void);
void mock_fail_next_sync(void);
void mock_set_lost(int kind);   // tinynv_device_lost answers this from now on (TINYNV_LOST_*)
int mock_is_device(const void *p);
const void *mock_shadow(const void *p, size_t n);
#endif
