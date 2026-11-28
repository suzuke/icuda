// New file (no macuda origin).
#include <unistd.h>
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

static cudaEvent_t timed(void) { cudaEvent_t e = NULL; CHECK(cudaEventCreate(&e) == cudaSuccess, "create"); return e; }

static int elapsed_between_records(void) {
  cudaStream_t s; cudaEvent_t a = timed(), b = timed();
  CHECK(cudaStreamCreate(&s) == cudaSuccess, "stream");
  CHECK(cudaEventRecord(a, s) == cudaSuccess, "record start");
  usleep(20000);
  CHECK(cudaEventRecord(b, s) == cudaSuccess, "record end");
  float ms = -1;
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaSuccess && ms >= 19.5f && ms < 2000.0f, "20 ms apart, measured %f ms", ms);
  usleep(20000);
  CHECK(cudaEventRecord(a, s) == cudaSuccess, "record start again");
  CHECK(cudaEventElapsedTime(&ms, b, a) == cudaSuccess && ms >= 19.5f && ms < 2000.0f, "a new record moves the stamp: %f ms", ms);
  return 0;
}
static int stamp_after_completion(void) {
  cudaEvent_t t = timed(), n = NULL;
  CHECK(cudaEventCreateWithFlags(&n, cudaEventDisableTiming) == cudaSuccess, "create untimed");
  int before = mock_event_syncs();
  CHECK(cudaEventRecord(t, 0) == cudaSuccess && mock_event_syncs() == before + 1, "a timed record waits for the event (%d waits)", mock_event_syncs() - before);
  before = mock_event_syncs();
  CHECK(cudaEventRecord(n, 0) == cudaSuccess && mock_event_syncs() == before, "an untimed record does not wait (%d waits)", mock_event_syncs() - before);
  return 0;
}
static int elapsed_refusals(void) {
  cudaEvent_t a = timed(), b = timed(), n = NULL, gone = timed();
  CHECK(cudaEventCreateWithFlags(&n, cudaEventDisableTiming) == cudaSuccess, "create untimed");
  CHECK(cudaEventRecord(a, 0) == cudaSuccess && cudaEventRecord(n, 0) == cudaSuccess && cudaEventRecord(gone, 0) == cudaSuccess, "records");
  CHECK(cudaEventDestroy(gone) == cudaSuccess, "destroy");
  float ms = -7;
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaErrorInvalidResourceHandle, "end never recorded");
  CHECK(cudaEventElapsedTime(&ms, b, a) == cudaErrorInvalidResourceHandle, "start never recorded");
  CHECK(cudaEventElapsedTime(&ms, a, n) == cudaErrorInvalidResourceHandle, "end made with cudaEventDisableTiming");
  CHECK(cudaEventElapsedTime(&ms, n, a) == cudaErrorInvalidResourceHandle, "start made with cudaEventDisableTiming");
  CHECK(cudaEventElapsedTime(&ms, a, gone) == cudaErrorInvalidResourceHandle, "a destroyed event");
  CHECK(cudaEventElapsedTime(&ms, a, NULL) == cudaErrorInvalidResourceHandle, "a NULL event");
  CHECK(ms == -7, "a refusal writes no time (wrote %f)", ms);
  CHECK(cudaEventElapsedTime(NULL, a, a) == cudaErrorInvalidValue, "no pointer to answer in");
  (void)cudaGetLastError();
  return 0;
}
static int failed_record_has_no_time(void) {
  cudaEvent_t a = timed(), b = timed();
  CHECK(cudaEventRecord(a, 0) == cudaSuccess && cudaEventRecord(b, 0) == cudaSuccess, "records");
  mock_fail_next_sync();
  CHECK(cudaEventRecord(b, 0) != cudaSuccess, "a record whose wait fails reports it");
  (void)cudaGetLastError();
  float ms = -7;
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaErrorLaunchFailure && ms == -7, "the failed wait is sticky and no time is written (wrote %f)", ms);
  (void)cudaGetLastError();
  return 0;
}
static int captured_record_has_no_time(void) {
  cudaStream_t s; cudaGraph_t g = NULL; cudaEvent_t a = timed(), b = timed();
  CHECK(cudaStreamCreate(&s) == cudaSuccess, "stream");
  CHECK(cudaEventRecord(a, s) == cudaSuccess && cudaEventRecord(b, s) == cudaSuccess, "records");
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "begin capture");
  CHECK(cudaEventRecord(b, s) == cudaSuccess, "record into the capture");
  float ms = -7;
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaErrorCapturedEvent, "the end is captured");
  CHECK(cudaStreamEndCapture(s, &g) == cudaSuccess, "end capture");
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaErrorInvalidResourceHandle && ms == -7, "a captured record is not an eager one (wrote %f)", ms);
  (void)cudaGetLastError();
  if (g) cudaGraphDestroy(g);
  return 0;
}


static const shim_case_t cases[] = {
  { "stream_create", "create", RED, stream_create },
  { "event_create", "create", RED, event_create },
  { "elapsed_between_records", "timing", RED, elapsed_between_records },
  { "stamp_after_completion", "timing", RED, stamp_after_completion },
  { "elapsed_refusals", "timing", RED, elapsed_refusals },
  { "failed_record_has_no_time", "timing", RED, failed_record_has_no_time },
  { "captured_record_has_no_time", "timing", RED, captured_record_has_no_time },
};
int main(int argc, char **argv) {
  return run_cases("events", cases, (int)(sizeof cases / sizeof cases[0]), argc, argv);
}
