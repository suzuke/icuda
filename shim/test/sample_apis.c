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


static const shim_case_t cases[] = {
  { "profiler_is_a_tool_hook", "matrixMul", RED, profiler_is_a_tool_hook },
};
int main(int argc, char **argv) {
  return run_cases("sample_apis", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
