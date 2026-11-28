// New file.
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
  size_t n;
  void *dst; const void *src;
  unsigned char params[64];
} mock_rec_t;
int mock_nrec(void);
mock_rec_t mock_rec(int i);
int mock_count(int kind, int from);
int mock_bad(void);
int mock_init_calls(void);
int mock_module_loads(void);
int mock_event_destroys(void);
int mock_event_syncs(void);
int mock_stream_is_legacy(tinynv_stream_t s);
int mock_any_recording(void);
void mock_fail_next_sync(void);
void mock_set_event_pending(int pending);
void mock_set_lost(int kind);
int mock_is_device(const void *p);
const void *mock_shadow(const void *p, size_t n);
#endif
