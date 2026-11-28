// New file (no macuda origin).
#include <cuda_runtime_api.h>
#include "mock_tinynv.h"
#include "harness.h"


static int stream_create(void) {
  cudaStream_t s = NULL;
  CHECK(cudaStreamCreate(&s) == cudaSuccess && s, "cudaStreamCreate gives a stream (%p)", (void *)s);
  CHECK(cudaStreamSynchronize(s) == cudaSuccess, "the new stream synchronises");
  CHECK(cudaStreamDestroy(s) == cudaSuccess, "the new stream is destroyed");
  CHECK(cudaStreamCreate(NULL) == cudaErrorInvalidValue, "no pointer to answer in");
  (void)cudaGetLastError();
  return 0;
}
static int event_create(void) {
  cudaEvent_t e = NULL;
  CHECK(cudaEventCreate(&e) == cudaSuccess && e, "cudaEventCreate gives an event (%p)", (void *)e);
  CHECK(cudaEventRecord(e, 0) == cudaSuccess, "the new event records");
  CHECK(cudaEventSynchronize(e) == cudaSuccess, "the new event synchronises");
  CHECK(cudaEventDestroy(e) == cudaSuccess, "the new event is destroyed");
  CHECK(cudaEventCreate(NULL) == cudaErrorInvalidValue, "no pointer to answer in");
  (void)cudaGetLastError();
  return 0;
}


static const shim_case_t cases[] = {
  { "stream_create", "create", RED, stream_create },
  { "event_create", "create", RED, event_create },
};
int main(int argc, char **argv) {
  return run_cases("events", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
