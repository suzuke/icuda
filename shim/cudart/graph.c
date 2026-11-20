// shim/cudart/graph.c - the CUDA-graph subset ggml-cuda uses: stream capture, instantiate, update, launch, and node
// introspection. A capture records what one stream is asked to do between cudaStreamBeginCapture and
// cudaStreamEndCapture (launches with their marshalled parameters, copies, fills, strided copies); an executable graph is
// a copy of that recording, and launching it replays the recording on the stream it is launched on.
// Origin: macuda cuda-shim/libtinycudart/graph.c @ 4dfe821. Audit E/F row "libtinycudart/graph.c": fix (M5, L4).
// Port:
//   M5  capture state is per stream (any number of streams may capture at once, each into its own graph), and the
//       capture mode is honoured: while a Global capture runs anywhere, or a ThreadLocal one on the calling thread, the
//       calls CUDA calls potentially unsafe (allocation, free, synchronous copies and fills, device synchronise) are
//       refused with cudaErrorStreamCaptureUnsupported and invalidate that capture. A synchronise of a capturing stream
//       is refused and invalidates it. Work on the legacy stream while a blocking stream captures is refused with
//       cudaErrorStreamCaptureImplicit. Peer copies and synchronous-API work on a capturing stream are recorded or
//       refused, never run eagerly and missed by the replay.
//       Node introspection is real: cudaGraphGetNodes returns a handle per recorded node, cudaGraphNodeGetType names
//       it, and cudaGraphKernelNodeGetAttribute answers for kernel nodes (every recorded launch has a 1x1x1 cluster,
//       because cudaLaunchKernelExC refuses any other). ggml-cuda CUDA_CHECKs these on Hopper and newer (sm_120).
//       A replay that fails while the driver is recording ends the recording before it returns (every exit path).
//   L4  events recorded on a capturing stream are ordering marks inside it; a wait on one from the same capture is a
//       no-op, and a wait that would join uncaptured work or another capture is cudaErrorStreamCaptureIsolation.
// Cross-stream capture (fork/join through events, ggml's opt-in GGML_CUDA_GRAPH_OPT) is not supported: a
// non-capturing stream that waits on an event recorded inside a capture gets cudaErrorNotSupported, and that capture is
// invalidated rather than ending without the joined work.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "icudart.h"

enum { N_LAUNCH, N_COPY, N_FILL, N_COPY2D };
#define NODE_MAGIC 0x69434e64u
// A recorded node. Its address inside a finished graph is the cudaGraphNode_t handed to the caller.
struct CUgraphNode_st {
  uint32_t magic;
  int kind;
  tinynv_kernel_t k;
  const char *name;   // the registered name, which lives as long as the process
  icudart_dim3 g, b;
  unsigned smem;
  size_t plen;
  unsigned char *params;   // the marshalled constant-bank bytes, exactly what tinynv_launch would be handed
  void *dst;
  const void *src;
  size_t n;
  int mkind, value;
  size_t dpitch, spitch, width, height;
};
typedef struct CUgraphNode_st gnode_t;
struct CUgraph_st { gnode_t *nodes; size_t n, cap; };
struct CUgraphExec_st { gnode_t *nodes; size_t n; tinynv_graph_t drv; tinynv_stream_t drv_stream; int drv_refused; };

struct icudart_capture {
  unsigned long id;
  enum cudaStreamCaptureMode mode;
  pthread_t owner;
  int invalid;
  icudart_stream_t *s;
  struct CUgraph_st *g;
  struct icudart_capture *next;
};

// One lock for every capture, graph and exec. g_active lets the launch and copy paths skip it when nothing captures.
static pthread_mutex_t g_glock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_active;
static struct icudart_capture *g_caps;   // the running captures
static unsigned long g_next_id = 1;
static _Atomic unsigned long g_captures, g_graph_launches, g_nodes_replayed, g_nodes_recorded, g_resident_records, g_resident_replays;

// live graphs and execs, so a handle this library did not make (or already destroyed) is refused, never followed
typedef struct { void **v; size_t n, cap; } reg_t;
static reg_t g_graphs, g_execs;
static int reg_add(reg_t *r, void *p) {
  if (r->n == r->cap) {
    size_t c = r->cap ? r->cap * 2 : 16;
    void **v = realloc(r->v, c * sizeof(*v));
    if (!v) return -1;
    r->v = v; r->cap = c;
  }
  r->v[r->n++] = p;
  return 0;
}
static int reg_has(const reg_t *r, const void *p) { for (size_t i = 0; i < r->n; i++) if (r->v[i] == p) return 1; return 0; }
static int reg_del(reg_t *r, const void *p) {
  for (size_t i = 0; i < r->n; i++) if (r->v[i] == p) { r->v[i] = r->v[--r->n]; return 0; }
  return -1;
}

static void free_nodes(gnode_t *nodes, size_t n) {
  if (!nodes) return;
  for (size_t i = 0; i < n; i++) free(nodes[i].params);
  free(nodes);
}
static void free_graph(struct CUgraph_st *g) { if (g) { free_nodes(g->nodes, g->n); free(g); } }
static gnode_t *clone_nodes(const gnode_t *src, size_t n) {
  gnode_t *out = calloc(n ? n : 1, sizeof(*out));
  if (!out) return NULL;
  for (size_t i = 0; i < n; i++) {
    out[i] = src[i];
    out[i].params = NULL;
    if (src[i].plen) {
      if (!(out[i].params = malloc(src[i].plen))) { free_nodes(out, i); return NULL; }
      memcpy(out[i].params, src[i].params, src[i].plen);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// what the launch and copy paths ask

int icudart_capturing(icudart_stream_t *s) {
  if (!atomic_load(&g_active)) return 0;
  pthread_mutex_lock(&g_glock);
  int r = s->cap != NULL;
  pthread_mutex_unlock(&g_glock);
  return r;
}
unsigned long icudart_capture_id(icudart_stream_t *s) {
  pthread_mutex_lock(&g_glock);
  unsigned long id = s->cap ? s->cap->id : 0;
  pthread_mutex_unlock(&g_glock);
  return id;
}
int icudart_capture_active(unsigned long id) {
  if (!id || !atomic_load(&g_active)) return 0;
  pthread_mutex_lock(&g_glock);
  int r = 0;
  for (struct icudart_capture *c = g_caps; c && !r; c = c->next) r = c->id == id;
  pthread_mutex_unlock(&g_glock);
  return r;
}
static void invalidate(struct icudart_capture *c, const char *why) {
  if (!c->invalid) icudart_log("capture %lu on stream %p invalidated: %s", c->id, (void *)c->s, why);
  c->invalid = 1;
}
cudaError_t icudart_capture_legacy_work(void) {
  if (!atomic_load(&g_active)) return cudaSuccess;
  cudaError_t e = cudaSuccess;
  pthread_mutex_lock(&g_glock);
  for (struct icudart_capture *c = g_caps; c; c = c->next)
    if (!(c->s->flags & cudaStreamNonBlocking)) { invalidate(c, "work on the legacy stream would have to join it"); e = cudaErrorStreamCaptureImplicit; }
  pthread_mutex_unlock(&g_glock);
  return icudart_err(e);
}
// a Global capture anywhere, or a ThreadLocal one this thread began, forbids the call
static int forbids(const struct icudart_capture *c) {
  return c->mode == cudaStreamCaptureModeGlobal || (c->mode == cudaStreamCaptureModeThreadLocal && pthread_equal(c->owner, pthread_self()));
}
cudaError_t icudart_capture_unsafe(const char *api) {
  if (!atomic_load(&g_active)) return cudaSuccess;
  cudaError_t e = cudaSuccess;
  pthread_mutex_lock(&g_glock);
  for (struct icudart_capture *c = g_caps; c; c = c->next)
    if (forbids(c)) { invalidate(c, api); e = cudaErrorStreamCaptureUnsupported; }
  pthread_mutex_unlock(&g_glock);
  if (e) icudart_log("%s refused: a stream capture is running in a mode that forbids it", api);
  return icudart_err(e);
}
cudaError_t icudart_capture_sync(icudart_stream_t *s, int whole_device) {
  if (!atomic_load(&g_active)) return cudaSuccess;
  if (whole_device) return icudart_capture_unsafe("cudaDeviceSynchronize");
  cudaError_t e = cudaSuccess;
  pthread_mutex_lock(&g_glock);
  if (s->cap) { invalidate(s->cap, "the capturing stream was synchronised"); e = cudaErrorStreamCaptureUnsupported; }
  pthread_mutex_unlock(&g_glock);
  return icudart_err(e);
}
cudaError_t icudart_capture_wait(icudart_stream_t *s, unsigned long ev_cap) {
  cudaError_t e = cudaSuccess;
  pthread_mutex_lock(&g_glock);
  if (s->cap) {
    if (s->cap->id != ev_cap) { invalidate(s->cap, "it waited on work outside the capture"); e = cudaErrorStreamCaptureIsolation; }
  } else {
    // a non-capturing stream waiting on an event inside a capture would join that capture (fork): not supported
    for (struct icudart_capture *c = g_caps; c; c = c->next) if (c->id == ev_cap) invalidate(c, "another stream tried to join it");
    e = cudaErrorNotSupported;
  }
  pthread_mutex_unlock(&g_glock);
  if (e == cudaErrorNotSupported) return icudart_unsupported("cross-stream capture (cudaStreamWaitEvent on an event recorded in a capture)", "one stream per capture");
  return icudart_err(e);
}

// a new node in s's capture, under the lock; NULL (and the capture invalidated) when the list cannot grow
static gnode_t *node_new(icudart_stream_t *s) {
  struct icudart_capture *c = s->cap;
  if (!c) return NULL;
  struct CUgraph_st *g = c->g;
  if (g->n == g->cap) {
    size_t cap = g->cap ? g->cap * 2 : 512;
    gnode_t *p = realloc(g->nodes, cap * sizeof(*p));
    if (!p) { invalidate(c, "out of memory recording a node"); return NULL; }
    g->nodes = p; g->cap = cap;
  }
  gnode_t *nd = &g->nodes[g->n++];
  memset(nd, 0, sizeof(*nd));
  nd->magic = NODE_MAGIC;
  atomic_fetch_add_explicit(&g_nodes_recorded, 1, memory_order_relaxed);
  return nd;
}
cudaError_t icudart_capture_launch(icudart_stream_t *s, tinynv_kernel_t k, const char *name, icudart_dim3 g, icudart_dim3 b,
                                   unsigned smem, const void *params, size_t plen) {
  unsigned char *copy = NULL;
  if (plen && !(copy = malloc(plen))) return icudart_err(cudaErrorMemoryAllocation);
  if (plen) memcpy(copy, params, plen);
  pthread_mutex_lock(&g_glock);
  gnode_t *nd = node_new(s);
  if (nd) { nd->kind = N_LAUNCH; nd->k = k; nd->name = name; nd->g = g; nd->b = b; nd->smem = smem; nd->plen = plen; nd->params = copy; }
  pthread_mutex_unlock(&g_glock);
  if (!nd) { free(copy); return icudart_err(cudaErrorMemoryAllocation); }
  return cudaSuccess;
}
cudaError_t icudart_capture_memcpy(icudart_stream_t *s, void *dst, const void *src, size_t n, int kind) {
  pthread_mutex_lock(&g_glock);
  gnode_t *nd = node_new(s);
  if (nd) { nd->kind = N_COPY; nd->dst = dst; nd->src = src; nd->n = n; nd->mkind = kind; }
  pthread_mutex_unlock(&g_glock);
  return nd ? cudaSuccess : icudart_err(cudaErrorMemoryAllocation);
}
cudaError_t icudart_capture_memset(icudart_stream_t *s, void *p, int v, size_t n) {
  pthread_mutex_lock(&g_glock);
  gnode_t *nd = node_new(s);
  if (nd) { nd->kind = N_FILL; nd->dst = p; nd->value = v; nd->n = n; }
  pthread_mutex_unlock(&g_glock);
  return nd ? cudaSuccess : icudart_err(cudaErrorMemoryAllocation);
}
// recorded, not run: not recording it rendered a blank image in macuda on 2026-09-19 (the replay was missing it)
cudaError_t icudart_capture_memcpy2d(icudart_stream_t *s, void *dst, size_t dpitch, const void *src, size_t spitch,
                                     size_t width, size_t height, int kind) {
  pthread_mutex_lock(&g_glock);
  gnode_t *nd = node_new(s);
  if (nd) { nd->kind = N_COPY2D; nd->dst = dst; nd->src = src; nd->mkind = kind; nd->dpitch = dpitch; nd->spitch = spitch; nd->width = width; nd->height = height; }
  pthread_mutex_unlock(&g_glock);
  return nd ? cudaSuccess : icudart_err(cudaErrorMemoryAllocation);
}

// ---------------------------------------------------------------------------------------------------------------------
// capture

cudaError_t cudaStreamBeginCapture(cudaStream_t h, enum cudaStreamCaptureMode mode) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if (mode != cudaStreamCaptureModeGlobal && mode != cudaStreamCaptureModeThreadLocal && mode != cudaStreamCaptureModeRelaxed)
    return icudart_err(cudaErrorInvalidValue);
  if (s->legacy) return icudart_err(cudaErrorStreamCaptureUnsupported);   // CUDA: the legacy stream cannot be captured
  struct icudart_capture *c = calloc(1, sizeof(*c));
  struct CUgraph_st *g = calloc(1, sizeof(*g));
  if (!c || !g) { free(c); free(g); return icudart_err(cudaErrorMemoryAllocation); }
  pthread_mutex_lock(&g_glock);
  if (s->cap) { pthread_mutex_unlock(&g_glock); free(c); free(g); return icudart_err(cudaErrorIllegalState); }
  c->id = g_next_id++; c->mode = mode; c->owner = pthread_self(); c->s = s; c->g = g;
  c->next = g_caps; g_caps = c;
  s->cap = c;
  atomic_fetch_add(&g_active, 1);
  pthread_mutex_unlock(&g_glock);
  atomic_fetch_add(&g_captures, 1);
  ICUDART_TRACE("graph capture %lu begins on stream %p (mode %d)", c->id, (void *)h, (int)mode);
  return cudaSuccess;
}
cudaError_t cudaStreamEndCapture(cudaStream_t h, cudaGraph_t *pGraph) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if (!pGraph) return icudart_err(cudaErrorInvalidValue);
  *pGraph = NULL;
  pthread_mutex_lock(&g_glock);
  struct icudart_capture *c = s->cap;
  if (!c) { pthread_mutex_unlock(&g_glock); return icudart_err(cudaErrorStreamCaptureUnmatched); }
  if (c->mode != cudaStreamCaptureModeRelaxed && !pthread_equal(c->owner, pthread_self())) {
    pthread_mutex_unlock(&g_glock);
    return icudart_err(cudaErrorStreamCaptureWrongThread);
  }
  for (struct icudart_capture **pp = &g_caps; *pp; pp = &(*pp)->next) if (*pp == c) { *pp = c->next; break; }
  s->cap = NULL;
  atomic_fetch_sub(&g_active, 1);
  struct CUgraph_st *g = c->g;
  int invalid = c->invalid, kept = !invalid && reg_add(&g_graphs, g) == 0;
  pthread_mutex_unlock(&g_glock);
  unsigned long id = c->id;
  free(c);
  if (!kept) { free_graph(g); return icudart_err(invalid ? cudaErrorStreamCaptureInvalidated : cudaErrorMemoryAllocation); }
  if (icudart_trace_on()) {
    // which part of the caller this capture is, named by its kernels (macuda's line; its checks read it)
    size_t counts[4] = { 0 };
    for (size_t i = 0; i < g->n; i++) counts[g->nodes[i].kind]++;
    char first[512] = "", last[512] = "";
    size_t fl = 0, ll = 0;
    for (size_t i = 0, shown = 0; i < g->n && shown < 3; i++)
      if (g->nodes[i].kind == N_LAUNCH && fl < sizeof first) { fl += (size_t)snprintf(first + fl, sizeof first - fl, " %s", g->nodes[i].name); shown++; }
    for (size_t i = g->n, shown = 0; i-- > 0 && shown < 3;)
      if (g->nodes[i].kind == N_LAUNCH && ll < sizeof last) { ll += (size_t)snprintf(last + ll, sizeof last - ll, " %s", g->nodes[i].name); shown++; }
    icudart_log("graphs: capture %lu holds %zu launches, %zu copies, %zu fills, %zu strided copies; first:%s ... last:%s", id,
                counts[N_LAUNCH], counts[N_COPY], counts[N_FILL], counts[N_COPY2D], first, last);
  }
  *pGraph = (cudaGraph_t)g;
  return cudaSuccess;
}
cudaError_t cudaStreamIsCapturing(cudaStream_t h, enum cudaStreamCaptureStatus *status) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if (!status) return icudart_err(cudaErrorInvalidValue);
  pthread_mutex_lock(&g_glock);
  *status = !s->cap ? cudaStreamCaptureStatusNone : s->cap->invalid ? cudaStreamCaptureStatusInvalidated : cudaStreamCaptureStatusActive;
  int implicit = 0;
  if (s->legacy) for (struct icudart_capture *c = g_caps; c; c = c->next) implicit |= !(c->s->flags & cudaStreamNonBlocking);
  pthread_mutex_unlock(&g_glock);
  // CUDA: asking about the legacy stream while a blocking stream captures is itself an implicit dependency
  return implicit ? icudart_err(cudaErrorStreamCaptureImplicit) : cudaSuccess;
}

// ---------------------------------------------------------------------------------------------------------------------
// graphs and executable graphs

static int graph_ok(const void *g) {
  pthread_mutex_lock(&g_glock);
  int r = g && reg_has(&g_graphs, g);
  pthread_mutex_unlock(&g_glock);
  return r;
}
cudaError_t cudaGraphInstantiate(cudaGraphExec_t *pExec, cudaGraph_t graph, unsigned long long flags) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!pExec || !graph_ok(graph)) return icudart_err(cudaErrorInvalidValue);
  if (flags) return icudart_unsupported("cudaGraphInstantiate(flags)", "only flags 0 (no auto-free, upload, device launch or priority)");
  struct CUgraph_st *g = (struct CUgraph_st *)graph;
  struct CUgraphExec_st *x = calloc(1, sizeof(*x));
  if (!x) return icudart_err(cudaErrorMemoryAllocation);
  if (!(x->nodes = clone_nodes(g->nodes, g->n))) { free(x); return icudart_err(cudaErrorMemoryAllocation); }
  x->n = g->n;
  pthread_mutex_lock(&g_glock);
  int rc = reg_add(&g_execs, x);
  pthread_mutex_unlock(&g_glock);
  if (rc) { free_nodes(x->nodes, x->n); free(x); return icudart_err(cudaErrorMemoryAllocation); }
  *pExec = (cudaGraphExec_t)x;
  return cudaSuccess;
}
static int exec_ok(const void *x) {
  pthread_mutex_lock(&g_glock);
  int r = x && reg_has(&g_execs, x);
  pthread_mutex_unlock(&g_glock);
  return r;
}
static void drop_resident(struct CUgraphExec_st *x) {
  if (x->drv) { tinynv_graph_free(x->drv_stream, x->drv); x->drv = NULL; }
  x->drv_refused = 0;
}
// An executable graph here is a copy of the recording, so updating it to any recording is exact: the result is what a
// fresh instantiate of that recording would be.
cudaError_t cudaGraphExecUpdate(cudaGraphExec_t exec, cudaGraph_t graph, cudaGraphExecUpdateResultInfo *info) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!exec_ok(exec) || !graph_ok(graph)) return icudart_err(cudaErrorInvalidValue);
  struct CUgraphExec_st *x = (struct CUgraphExec_st *)exec;
  struct CUgraph_st *g = (struct CUgraph_st *)graph;
  gnode_t *fresh = clone_nodes(g->nodes, g->n);
  if (!fresh) return icudart_err(cudaErrorMemoryAllocation);
  drop_resident(x);   // the new recording is a different token
  free_nodes(x->nodes, x->n);
  x->nodes = fresh;
  x->n = g->n;
  if (info) { memset(info, 0, sizeof(*info)); info->result = cudaGraphExecUpdateSuccess; }
  return cudaSuccess;
}
static cudaError_t replay_copy(icudart_stream_t *s, gnode_t *nd) {
  switch (nd->kind) {
    case N_COPY: return icudart_memcpy(s, nd->dst, nd->src, nd->n, nd->mkind, 0);
    case N_FILL: return icudart_memset(s, nd->dst, nd->value, nd->n, 0);
    case N_COPY2D: return icudart_memcpy2d(s, nd->dst, nd->dpitch, nd->src, nd->spitch, nd->width, nd->height, nd->mkind);
    default: return cudaSuccess;
  }
}
// Each node in order, through the paths a direct call takes (so a launch onto a capturing stream is recorded there).
static cudaError_t replay_all(icudart_stream_t *s, struct CUgraphExec_st *x, int launches, int copies) {
  for (size_t i = 0; i < x->n; i++) {
    gnode_t *nd = &x->nodes[i];
    cudaError_t r = cudaSuccess;
    if (nd->kind != N_LAUNCH) r = copies ? replay_copy(s, nd) : cudaSuccess;
    else if (launches) r = icudart_capturing(s) ? icudart_capture_launch(s, nd->k, nd->name, nd->g, nd->b, nd->smem, nd->params, nd->plen)
                                                : icudart_launch_now(s, nd->k, nd->name, nd->g, nd->b, nd->smem, nd->params, nd->plen);
    if (r) { icudart_log("graph launch: node %zu (%s) failed", i, nd->kind == N_LAUNCH ? nd->name : "copy/fill"); return r; }
  }
  return cudaSuccess;
}
// One replay. With the driver keeping the token resident (TINYNV_GRAPH_RESIDENT=1), the first replay records it there -
// the copies run, the launches are recorded rather than run, and sealing runs the token as one chain - and every replay
// after that is the copies followed by one batch. The driver's recording needs every copy and fill before the first
// launch (they run on the copy queue ahead of the chain); a recording where they are not, or one the driver declines,
// is replayed launch by launch.
cudaError_t cudaGraphLaunch(cudaGraphExec_t exec, cudaStream_t h) {
  cudaError_t e = icudart_enter();
  icudart_stream_t *s;
  if (e || (e = icudart_stream(h, &s))) return e;
  if (!exec_ok(exec)) return icudart_err(cudaErrorInvalidValue);
  struct CUgraphExec_st *x = (struct CUgraphExec_st *)exec;
  if (s->legacy && (e = icudart_capture_legacy_work())) return e;
  int capturing = icudart_capturing(s);
  if (x->drv && !capturing && x->drv_stream == s->nv) {
    if ((e = replay_all(s, x, 0, 1))) return e;
    tinynv_status_t st = tinynv_graph_launch(s->nv, x->drv);
    if (st != TINYNV_OK) return icudart_status(st, 1, "replaying the resident token");
    atomic_fetch_add(&g_resident_replays, 1);
  } else {
    int recording = 0;
    if (!capturing && !x->drv && !x->drv_refused) {
      int launches_seen = 0, ordered = 1;
      for (size_t i = 0; i < x->n; i++) { if (x->nodes[i].kind == N_LAUNCH) launches_seen = 1; else if (launches_seen) ordered = 0; }
      tinynv_status_t st = ordered ? tinynv_graph_begin(s->nv) : TINYNV_ERR_UNSUPPORTED;
      if (st == TINYNV_OK) recording = 1;
      else { x->drv_refused = 1; if (st != TINYNV_ERR_UNSUPPORTED) icudart_log("the token will not be kept resident (%s); replaying launch by launch", tinynv_last_error()); }
    }
    e = replay_all(s, x, 1, 1);
    if (recording) {
      // M5: the recording ends on every path, failed replay included. Sealing runs what was recorded, which is the
      // work that preceded the failure, as a direct replay would have run it.
      tinynv_graph_t drv = NULL;
      tinynv_status_t st = tinynv_graph_end(s->nv, &drv);
      if (e || st != TINYNV_OK || !drv) {
        if (drv) tinynv_graph_free(s->nv, drv);
        x->drv_refused = 1;
        if (e) return e;
        icudart_log("the token could not be kept resident (%s); replaying launch by launch", tinynv_last_error());
        if ((e = replay_all(s, x, 1, 0))) return e;   // the recorded launches did not run: run them now
      } else {
        x->drv = drv; x->drv_stream = s->nv;
        atomic_fetch_add(&g_resident_records, 1);
      }
    } else if (e) return e;
  }
  atomic_fetch_add(&g_graph_launches, 1);
  atomic_fetch_add(&g_nodes_replayed, x->n);
  return cudaSuccess;
}
cudaError_t cudaGraphDestroy(cudaGraph_t graph) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  pthread_mutex_lock(&g_glock);
  int rc = graph ? reg_del(&g_graphs, graph) : -1;
  pthread_mutex_unlock(&g_glock);
  if (rc) return icudart_err(cudaErrorInvalidValue);
  free_graph((struct CUgraph_st *)graph);
  return cudaSuccess;
}
cudaError_t cudaGraphExecDestroy(cudaGraphExec_t exec) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  pthread_mutex_lock(&g_glock);
  int rc = exec ? reg_del(&g_execs, exec) : -1;
  pthread_mutex_unlock(&g_glock);
  if (rc) return icudart_err(cudaErrorInvalidValue);
  struct CUgraphExec_st *x = (struct CUgraphExec_st *)exec;
  drop_resident(x);
  free_nodes(x->nodes, x->n);
  free(x);
  return cudaSuccess;
}

// ---------------------------------------------------------------------------------------------------------------------
// node introspection (ggml-cuda ggml_cuda_graph_get_clusters, Hopper and newer: CUDA_CHECKed)

cudaError_t cudaGraphGetNodes(cudaGraph_t graph, cudaGraphNode_t *nodes, size_t *numNodes) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  if (!numNodes || !graph_ok(graph)) return icudart_err(cudaErrorInvalidValue);
  struct CUgraph_st *g = (struct CUgraph_st *)graph;
  if (!nodes) { *numNodes = g->n; return cudaSuccess; }
  // CUDA: at most *numNodes handles; a larger array gets NULL past the end and *numNodes the real count
  size_t want = *numNodes;
  for (size_t i = 0; i < want; i++) nodes[i] = i < g->n ? (cudaGraphNode_t)&g->nodes[i] : NULL;
  if (want > g->n) *numNodes = g->n;
  return cudaSuccess;
}
// the node behind a handle, if it is one of a live graph's; caller holds no lock
static gnode_t *node_of(cudaGraphNode_t h) {
  gnode_t *r = NULL;
  pthread_mutex_lock(&g_glock);
  for (size_t i = 0; i < g_graphs.n && !r; i++) {
    struct CUgraph_st *g = g_graphs.v[i];
    if (g->n && (uintptr_t)h >= (uintptr_t)g->nodes && (uintptr_t)h < (uintptr_t)(g->nodes + g->n) &&
        ((uintptr_t)h - (uintptr_t)g->nodes) % sizeof(gnode_t) == 0)
      r = (gnode_t *)h;
  }
  pthread_mutex_unlock(&g_glock);
  return r;
}
cudaError_t cudaGraphNodeGetType(cudaGraphNode_t node, enum cudaGraphNodeType *pType) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  gnode_t *nd = node_of(node);
  if (!nd || !pType) return icudart_err(cudaErrorInvalidValue);
  *pType = nd->kind == N_LAUNCH ? cudaGraphNodeTypeKernel : nd->kind == N_FILL ? cudaGraphNodeTypeMemset : cudaGraphNodeTypeMemcpy;
  return cudaSuccess;
}
cudaError_t cudaGraphKernelNodeGetAttribute(cudaGraphNode_t node, cudaKernelNodeAttrID attr, cudaKernelNodeAttrValue *value) {
  cudaError_t e = icudart_enter();
  if (e) return e;
  gnode_t *nd = node_of(node);
  if (!nd || nd->kind != N_LAUNCH || !value) return icudart_err(cudaErrorInvalidValue);
  memset(value, 0, sizeof(*value));
  switch (attr) {
    case cudaLaunchAttributeClusterDimension:   // every recorded launch ran without a cluster: 1x1x1
      value->clusterDim.x = value->clusterDim.y = value->clusterDim.z = 1;
      return cudaSuccess;
    case cudaLaunchAttributeCooperative: case cudaLaunchAttributePriority:
      return cudaSuccess;   // 0: neither is ever set on a launch here
    default:
      return icudart_unsupported("cudaGraphKernelNodeGetAttribute(attribute)", "only cluster dimension, cooperative and priority are recorded");
  }
}

// at exit, whenever a capture happened: how much of the run was replayed rather than issued by the caller
void icudart_graph_stats(void) {
  if (!atomic_load(&g_captures) || !icudart_trace_on()) return;
  icudart_log("graphs: %lu captures recorded %lu nodes; %lu graph launches replayed %lu nodes; %lu tokens kept resident by the driver, %lu replays as one batch",
              (unsigned long)g_captures, (unsigned long)g_nodes_recorded, (unsigned long)g_graph_launches,
              (unsigned long)g_nodes_replayed, (unsigned long)g_resident_records, (unsigned long)g_resident_replays);
}
