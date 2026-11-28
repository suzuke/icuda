// New file (no macuda origin).
#include <cuda_runtime_api.h>
#include <cuda_profiler_api.h>
#include "mock_tinynv.h"
#include "harness.h"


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
  (void)cudaGetLastError();
  if (g) cudaGraphDestroy(g);
  return 0;
}


static const shim_case_t cases[] = {
  { "profiler_is_a_tool_hook", "matrixMul", RED, profiler_is_a_tool_hook },
  { "event_query", "asyncAPI", RED, event_query },
};
int main(int argc, char **argv) {
  return run_cases("sample_apis", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
