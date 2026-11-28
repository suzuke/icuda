// New file (no macuda origin).
#include <cuda_runtime_api.h>
#include <cuda_profiler_api.h>
#include <cublas_v2.h>
#include "mock_tinynv.h"
#include "harness.h"
#include "fixture.h"


void **__cudaRegisterFatBinary(void *fat);
void __cudaRegisterFatBinaryEnd(void **h);
void __cudaRegisterFunction(void **h, const char *hostFun, char *devFun, const char *name, int tl, void *a, void *b, void *c, void *d, int *e);
static char k_ok, k_unregistered;
static void register_kernels(void) {
  make_fatbin();
  void **mod = __cudaRegisterFatBinary(&g_wrap);
  __cudaRegisterFunction(mod, &k_ok, (char *)"k_ok", "k_ok", -1, 0, 0, 0, 0, 0);
  __cudaRegisterFatBinaryEnd(mod);
}


static int profiler_is_a_tool_hook(void) {
  CHECK(cudaProfilerStart() == cudaSuccess && cudaProfilerStop() == cudaSuccess, "start and stop with no tool attached");
  CHECK(cudaProfilerStart() == cudaSuccess && cudaProfilerStart() == cudaSuccess, "starting twice has no effect");
  mock_fail_next_sync();
  CHECK(cudaDeviceSynchronize() != cudaSuccess, "a failed wait");
  CHECK(cudaProfilerStart() == cudaErrorLaunchFailure, "start reports the sticky error of earlier work");
  CHECK(cudaProfilerStop() == cudaErrorLaunchFailure, "and so does stop");
  return 0;
}

static int event_query(void) {
  cudaEvent_t t = NULL, n = NULL, gone = NULL;
  CHECK(cudaEventCreate(&t) == cudaSuccess && cudaEventCreateWithFlags(&n, cudaEventDisableTiming) == cudaSuccess, "two events");
  CHECK(cudaEventQuery(n) == cudaSuccess, "a never-recorded event has no work to wait for");
  CHECK(cudaEventRecord(n, 0) == cudaSuccess, "record the untimed event");
  mock_set_event_pending(1);
  CHECK(cudaEventQuery(n) == cudaErrorNotReady, "its work is not done");
  CHECK(cudaGetLastError() == cudaSuccess, "NotReady is not recorded as an error");
  mock_set_event_pending(0);
  CHECK(cudaEventQuery(n) == cudaSuccess, "its work is done");
  CHECK(cudaEventRecord(t, 0) == cudaSuccess && cudaEventQuery(t) == cudaSuccess, "a timed record has completed when it returns");
  CHECK(cudaEventCreate(&gone) == cudaSuccess && cudaEventDestroy(gone) == cudaSuccess, "a destroyed event");
  CHECK(cudaEventQuery(gone) == cudaErrorInvalidResourceHandle, "is refused");
  CHECK(cudaEventQuery(NULL) == cudaErrorInvalidResourceHandle, "and so is NULL");
  (void)cudaGetLastError();
  cudaStream_t s; cudaGraph_t g = NULL;
  CHECK(cudaStreamCreate(&s) == cudaSuccess && cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture");
  CHECK(cudaEventRecord(n, s) == cudaSuccess, "record into the capture");
  CHECK(cudaEventQuery(n) == cudaErrorCapturedEvent, "a captured event cannot be queried while its capture runs");
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess, "end capture");
  CHECK(cudaEventQuery(n) == cudaSuccess, "after the capture, the event recorded in it has no work to wait for");
  (void)cudaGetLastError();
  if (g) cudaGraphDestroy(g);
  return 0;
}

static int strided_ok(const float *v, int len, int inc, int n, const float *want, const void *gap) {
  for (int i = 0; i < len; i++) {
    if (i % inc == 0 && i / inc < n) { if (v[i] != want[i / inc]) return 0; }
    else if (memcmp(&v[i], gap, sizeof(float))) return 0;
  }
  return 1;
}
static int cublas_vectors(void) {
  float *d = NULL, x[64], back[16], gap;
  for (int i = 0; i < 64; i++) x[i] = (float)(i + 1);
  for (int i = 0; i < 16; i++) back[i] = -1.f;
  memset(&gap, 0xab, sizeof gap);
  CHECK(cudaMalloc((void **)&d, 64 * sizeof(float)) == cudaSuccess && d, "a device vector");
  CHECK(cudaMemset(d, 0xab, 64 * sizeof(float)) == cudaSuccess, "filled with 0xab");
  CHECK(cublasSetVector(4, sizeof(float), x, 2, d, 3) == CUBLAS_STATUS_SUCCESS, "set 4 elements, host stride 2, device stride 3");
  const float sent[4] = { 1, 3, 5, 7 }, minus = -1.f;
  CHECK(strided_ok(mock_shadow(d, 64 * sizeof(float)), 64, 3, 4, sent, &gap), "x[0], x[2], x[4], x[6] are at y[0], y[3], y[6], y[9]; every other element is untouched");
  CHECK(cublasGetVector(4, sizeof(float), d, 3, back, 5) == CUBLAS_STATUS_SUCCESS, "get them back, device stride 3, host stride 5");
  CHECK(strided_ok(back, 16, 5, 4, sent, &minus), "they are at back[0], back[5], back[10], back[15]; the rest untouched");
  CHECK(cublasSetVector(0, sizeof(float), x, 1, d, 1) == CUBLAS_STATUS_SUCCESS, "n 0 copies nothing");
  CHECK(cublasSetVector(-1, sizeof(float), x, 1, d, 1) == CUBLAS_STATUS_INVALID_VALUE, "n < 0");
  CHECK(cublasSetVector(4, 0, x, 1, d, 1) == CUBLAS_STATUS_INVALID_VALUE, "elemSize 0");
  CHECK(cublasSetVector(4, sizeof(float), x, 0, d, 1) == CUBLAS_STATUS_INVALID_VALUE, "incx 0");
  CHECK(cublasGetVector(4, sizeof(float), d, 1, back, -1) == CUBLAS_STATUS_INVALID_VALUE, "incy < 0");
  CHECK(cublasSetVector(4, sizeof(float), x, 1, back, 1) == CUBLAS_STATUS_MAPPING_ERROR, "a host destination for set");
  CHECK(cublasGetVector(4, sizeof(float), x, 1, back, 1) == CUBLAS_STATUS_MAPPING_ERROR, "a host source for get");
  CHECK(cublasSetVector(64, sizeof(float), x, 1, d + 1, 1) == CUBLAS_STATUS_MAPPING_ERROR, "a range past the end of the allocation");
  CHECK(back[1] == -1.f, "a refused get writes nothing");
  float *e = NULL;
  const float last[4] = { 1, 2, 3, 4 };
  CHECK(cudaMalloc((void **)&e, 10 * sizeof(float)) == cudaSuccess && e, "a 10-element device vector");
  CHECK(cudaMemset(e, 0xab, 10 * sizeof(float)) == cudaSuccess, "filled with 0xab");
  CHECK(cublasSetVector(4, sizeof(float), x, 1, e, 3) == CUBLAS_STATUS_SUCCESS, "4 elements at device stride 3 end at its last element");
  CHECK(strided_ok(mock_shadow(e, 10 * sizeof(float)), 10, 3, 4, last, &gap), "x[0..3] are at e[0], e[3], e[6], e[9]");
  CHECK(cublasSetVector(4, sizeof(float), x, 1, e + 1, 3) == CUBLAS_STATUS_MAPPING_ERROR, "one element further, the last one is past the end");
  (void)cudaGetLastError();
  return 0;
}

static int p2p_attribute(void) {
  int v = -7;
  CHECK(cudaDeviceGetP2PAttribute(&v, cudaDevP2PAttrAccessSupported, 0, 0) == cudaErrorInvalidDevice, "device 0 with itself is the same device");
  CHECK(cudaDeviceGetP2PAttribute(&v, cudaDevP2PAttrPerformanceRank, 0, 1) == cudaErrorInvalidDevice, "there is no device 1");
  CHECK(cudaDeviceGetP2PAttribute(&v, cudaDevP2PAttrNativeAtomicSupported, -1, 0) == cudaErrorInvalidDevice, "nor a device -1");
  CHECK(cudaDeviceGetP2PAttribute(NULL, cudaDevP2PAttrAccessSupported, 0, 1) == cudaErrorInvalidValue, "no pointer to answer in");
  CHECK(cudaDeviceGetP2PAttribute(&v, (enum cudaDeviceP2PAttr)99, 0, 1) == cudaErrorInvalidValue, "not an attribute");
  CHECK(v == -7, "a refusal writes nothing (wrote %d)", v);
  CHECK(cudaGetLastError() == cudaErrorInvalidValue, "the last refusal is the last error");
  return 0;
}

static int stream_priorities(void) {
  int least = -7, greatest = -7, sup = -1;
  CHECK(cudaDeviceGetAttribute(&sup, cudaDevAttrStreamPrioritiesSupported, 0) == cudaSuccess && sup == 0, "the device reports no stream priorities (%d)", sup);
  CHECK(cudaDeviceGetStreamPriorityRange(&least, &greatest) == cudaSuccess && least == 0 && greatest == 0,
        "so the range is 0 to 0, as the header says for such a device (%d, %d)", least, greatest);
  least = -7;
  CHECK(cudaDeviceGetStreamPriorityRange(&least, NULL) == cudaSuccess && least == 0, "either pointer may be NULL");
  CHECK(cudaDeviceGetStreamPriorityRange(NULL, NULL) == cudaSuccess, "or both");
  cudaStream_t s = NULL; cudaGraph_t g = NULL; enum cudaStreamCaptureStatus cs;
  CHECK(cudaStreamCreateWithPriority(&s, cudaStreamDefault, -5) == cudaSuccess && s, "a priority outside the range is clamped, not refused");
  CHECK(cudaStreamSynchronize(s) == cudaSuccess && cudaStreamDestroy(s) == cudaSuccess, "the stream is a real one");
  s = NULL;
  CHECK(cudaStreamCreateWithPriority(&s, cudaStreamNonBlocking, 0) == cudaSuccess && s, "a non-blocking stream");
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess && cudaStreamIsCapturing(0, &cs) == cudaSuccess,
        "its capture does not join the legacy stream: the flag is kept");
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess, "end capture");
  if (g) cudaGraphDestroy(g);
  CHECK(cudaStreamCreateWithPriority(&s, 0x80, 0) == cudaErrorInvalidValue, "unknown flags are refused");
  CHECK(cudaStreamCreateWithPriority(NULL, cudaStreamDefault, 0) == cudaErrorInvalidValue, "no pointer to answer in");
  (void)cudaGetLastError();
  mock_fail_next_sync();
  CHECK(cudaDeviceSynchronize() != cudaSuccess, "a failed wait");
  least = greatest = -7;
  CHECK(cudaDeviceGetStreamPriorityRange(&least, &greatest) == cudaErrorLaunchFailure, "the range reports the sticky error of earlier work");
  CHECK(least == -7 && greatest == -7, "and writes nothing (%d, %d)", least, greatest);
  return 0;
}

static int cache_config_is_a_hint(void) {
  register_kernels();
  CHECK(cudaFuncSetCacheConfig(&k_ok, cudaFuncCachePreferL1) == cudaSuccess, "a preference for a kernel with device code");
  CHECK(cudaFuncSetCacheConfig(&k_ok, cudaFuncCachePreferNone) == cudaSuccess, "and back to none");
  CHECK(cudaFuncSetCacheConfig(&k_unregistered, cudaFuncCachePreferL1) == cudaErrorInvalidDeviceFunction, "a function with no device code is refused");
  CHECK(cudaGetLastError() == cudaErrorInvalidDeviceFunction, "and is the last error");
  return 0;
}
static int limits_are_refused(void) {
  for (int l = cudaLimitStackSize; l <= cudaLimitPersistingL2CacheSize; l++)
    CHECK(cudaDeviceSetLimit((enum cudaLimit)l, 8192) == cudaErrorUnsupportedLimit, "limit %d is refused, not silently accepted", l);
  CHECK(cudaDeviceSetLimit((enum cudaLimit)99, 0) == cudaErrorUnsupportedLimit, "so is a value that is not a limit");
  CHECK(cudaGetLastError() == cudaErrorUnsupportedLimit, "the refusal is the last error");
  return 0;
}

static int graph_instantiate_and_upload(void) {
  cudaStream_t s; cudaGraph_t g = NULL; cudaGraphExec_t x = NULL, x2 = NULL;
  unsigned char *d = NULL;
  CHECK(cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking) == cudaSuccess && cudaMalloc((void **)&d, 64) == cudaSuccess, "a stream and 64 bytes");
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess && cudaMemsetAsync(d, 7, 64, s) == cudaSuccess &&
        cudaStreamEndCapture(s, &g) == cudaSuccess && g, "a captured memset");
  CHECK(cudaGraphInstantiateWithFlags(&x, g, 0) == cudaSuccess && x, "instantiated with flags 0");
  CHECK(cudaGraphUpload(x, s) == cudaSuccess && cudaStreamSynchronize(s) == cudaSuccess, "uploaded");
  CHECK(mock_count(MOCK_SET, 0) == 0, "an upload runs nothing (%d memsets)", mock_count(MOCK_SET, 0));
  CHECK(cudaGraphLaunch(x, s) == cudaSuccess && cudaStreamSynchronize(s) == cudaSuccess, "launched");
  const unsigned char *sh = mock_shadow(d, 64);
  CHECK(mock_count(MOCK_SET, 0) == 1 && sh && sh[0] == 7 && sh[63] == 7, "the launch ran the memset (%d)", mock_count(MOCK_SET, 0));
  CHECK(cudaGraphInstantiateWithFlags(&x2, g, cudaGraphInstantiateFlagAutoFreeOnLaunch) == cudaErrorNotSupported, "other flags are not supported");
  CHECK(cudaGraphInstantiateWithFlags(&x2, (cudaGraph_t)d, 0) == cudaErrorInvalidValue, "not a graph");
  cudaGraph_t g2 = NULL;
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess && cudaGraphUpload(x, s) == cudaSuccess,
        "an upload into a capturing stream succeeds");
  CHECK(cudaStreamEndCapture(s, &g2) == cudaSuccess, "and leaves the capture intact");
  if (g2) cudaGraphDestroy(g2);
  CHECK(cudaGraphUpload((cudaGraphExec_t)d, s) == cudaErrorInvalidValue, "not an executable graph");
  CHECK(cudaGraphUpload(x, (cudaStream_t)d) == cudaErrorInvalidResourceHandle, "not a stream");
  CHECK(cudaGraphExecDestroy(x) == cudaSuccess && cudaGraphUpload(x, s) == cudaErrorInvalidValue, "a destroyed executable graph");
  (void)cudaGetLastError();
  cudaGraphDestroy(g);
  return 0;
}


static const shim_case_t cases[] = {
  { "profiler_is_a_tool_hook", "matrixMul", RED, profiler_is_a_tool_hook },
  { "event_query", "asyncAPI", RED, event_query },
  { "cublas_vectors", "simpleCUBLAS", RED, cublas_vectors },
  { "p2p_attribute", "topologyQuery", RED, p2p_attribute },
  { "stream_priorities", "StreamPriorities", RED, stream_priorities },
  { "cache_config_is_a_hint", "interval", RED, cache_config_is_a_hint },
  { "limits_are_refused", "interval", RED, limits_are_refused },
  { "graph_instantiate_and_upload", "cudaGraphsPerfScaling", RED, graph_instantiate_and_upload },
};
int main(int argc, char **argv) {
  return run_cases("sample_apis", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
