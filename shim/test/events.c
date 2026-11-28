// New file (no macuda origin).
#include <time.h>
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
  cudaStream_t nb = NULL; enum cudaStreamCaptureStatus cs;
  CHECK(cudaStreamCreate(&s) == cudaSuccess && cudaStreamCreateWithFlags(&nb, cudaStreamNonBlocking) == cudaSuccess, "two streams");
  CHECK(cudaStreamBeginCapture(nb, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture the non-blocking stream");
  CHECK(cudaStreamIsCapturing(0, &cs) == cudaSuccess, "a non-blocking capture does not join the legacy stream");
  cudaGraph_t g = NULL;
  CHECK(cudaStreamEndCapture(nb, &g) == cudaSuccess, "end");
  if (g) cudaGraphDestroy(g);
  CHECK(cudaStreamBeginCapture(s, cudaStreamCaptureModeRelaxed) == cudaSuccess, "capture the cudaStreamCreate stream");
  CHECK(cudaStreamIsCapturing(0, &cs) == cudaErrorStreamCaptureImplicit, "cudaStreamCreate gives a blocking (cudaStreamDefault) stream");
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
  cudaEvent_t a = NULL, b = NULL; float ms = -1;
  int before = mock_event_syncs();
  CHECK(cudaEventCreate(&a) == cudaSuccess && cudaEventCreate(&b) == cudaSuccess, "two events");
  CHECK(cudaEventRecord(a, 0) == cudaSuccess && cudaEventRecord(b, 0) == cudaSuccess && mock_event_syncs() == before + 2, "cudaEventCreate events are timed: each record waits");
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaSuccess && ms >= 0, "and have a time (%f)", ms);
  (void)cudaGetLastError();
  return 0;
}

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static cudaEvent_t timed(void) { cudaEvent_t e = NULL; CHECK(cudaEventCreate(&e) == cudaSuccess, "create"); return e; }

static int elapsed_between_records(void) {
  cudaStream_t s; cudaEvent_t a = timed(), b = timed();
  CHECK(cudaStreamCreate(&s) == cudaSuccess, "stream");
  double t0 = now_ms();
  CHECK(cudaEventRecord(a, s) == cudaSuccess, "record start");
  double t1 = now_ms();
  usleep(20000);
  double t2 = now_ms();
  CHECK(cudaEventRecord(b, s) == cudaSuccess, "record end");
  double t3 = now_ms();
  float ms = -1;
  CHECK(cudaEventElapsedTime(&ms, a, b) == cudaSuccess && ms >= t2 - t1 - 0.01 && ms <= t3 - t0 + 0.01,
        "measured %f ms, between the %f ms that surely separate the stamps and the %f ms around both records", ms, t2 - t1, t3 - t0);
  usleep(20000);
  double t4 = now_ms();
  CHECK(cudaEventRecord(a, s) == cudaSuccess, "record start again");
  double t5 = now_ms();
  CHECK(cudaEventElapsedTime(&ms, b, a) == cudaSuccess && ms >= t4 - t3 - 0.01 && ms <= t5 - t2 + 0.01,
        "a new record moves the stamp: %f ms, within [%f, %f]", ms, t4 - t3, t5 - t2);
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
