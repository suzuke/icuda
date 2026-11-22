// Written for module D (D-H5, and D-H3's exec half): a failure part-way through building or handing over work leaves
// the exec in a state nothing downstream can trust - a chain already forgotten, a copy acquire claimed but never
// emitted, a batch begun and abandoned, a submit that did not land. The exec must say so once and then refuse: a sticky
// poisoned state, set at the failure, reported by every later call, and `in_chain_flush` never left set.
// On the card-free harness (exec_harness.h): the real exec, recording stand-ins that can be told to fail.
//
// PRE-REGISTERED (before the fix, 3e5c1aa's split): a launch method refused inside a flush leaves in_chain_flush set
// and the next upload, copy and wait go ahead; a refused copy method and a refused submit leave nothing behind and the
// next call goes ahead. Every arm fails.
// PRE-REGISTERED (verifier, 2026-11-20): `fault` fails with the flush wrapper's poison removed; `ring` and `ringce` fail
// before exi_ring (the query failed and nothing was poisoned).
// PRE-REGISTERED (fix/rmalloc-0x56, 2026-11-20): `lap` fails on 75c9eb7. The first model on the card (logs/card-fault-
// 20261120-150014-model, client.err:1863) was poisoned with "a batch was begun and never handed over (gsp-rm refused rpc
// 103 with result 0x56)" while decoding correctly: batch_begin counts its batch open before it takes command space, the
// arena then waits for a piece's last lap (or flushes on a wrap) through tinynv_exec_wait/flush, and their exi_refuse
// read the batch being built as abandoned. The 0x56 was the boot's tolerated RM_USER_SHARED_DATA refusal (gsp.c
// sensors_init), still in the error slot: no RM_ALLOC was made mid-decode. `wrap` (the command region coming round, which
// macuda's run of the same model does once) is the path the card took; `lap` is the piece wait on a later lap.
#include "exec_harness.h"
#include <time.h>

static void *land_later(void *arg) {
  (void)arg;
  struct timespec ts = {0, 20 * 1000 * 1000};
  nanosleep(&ts, NULL);
  h_retire_now();
  return NULL;
}

static int poisoned_says(const char *what) {
  int ok = strstr(tinynv_last_error(), "poisoned") != NULL;
  if (!ok) printf("    %s: last error is \"%s\"\n", what, tinynv_last_error());
  return ok;
}
static void after_poison(tinynv_exec_t *ex, const char *arm, const char *cause) {
  static uint32_t data[16];
  CHECK(ex->in_chain_flush == 0, "%s: in_chain_flush is left set after the failure", arm);
  CHECK(tinynv_exec_upload(ex, 0x5000, data, 16) == -1 && poisoned_says("upload"), "%s: a later upload is not refused as poisoned", arm);
  CHECK(strstr(tinynv_last_error(), cause) != NULL, "%s: the refusal does not carry the first cause (\"%s\"): %s", arm, cause, tinynv_last_error());
  CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1 && poisoned_says("copy"), "%s: a later copy is not refused as poisoned", arm);
  launch(ex, 0xC000);
  CHECK(tinynv_exec_flush(ex) == -1 && poisoned_says("flush"), "%s: a later flush is not refused as poisoned", arm);
  double t0 = tinynv_now_s();
  CHECK(tinynv_exec_wait(ex, ex->reserved + 100, 5.0) == -1 && poisoned_says("wait") && tinynv_now_s() - t0 < 1.0,
        "%s: a later wait does not refuse at once as poisoned", arm);
}

int main(void) {
  { // a launch method refused inside the flush, after the chain was taken and in_chain_flush set
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    launch(ex, 0xB000);
    h_fail_launch = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "flush: a refused launch method did not fail the flush");
    after_poison(ex, "flush", "h_fail_launch");
  }
  { // a batch begun and then abandoned: the copy method refused after batch_begin committed its acquires
    tinynv_exec_t *ex = fresh();
    h_fail_copy = 1;
    CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1, "copy: a refused copy method did not fail the copy");
    after_poison(ex, "copy", "h_fail_copy");
  }
  { // the submit's transport write did not land (D-H3): nothing after it may build on the batch
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    h_fail_submit = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "submit: a submit that did not land did not fail the flush");
    after_poison(ex, "submit", "h_fail_submit");
  }
  { // (verifier) a failure inside the flush that nothing below poisons - the firmware reports a fault after the chain
    // went: only the flush wrapper's own poison (flush.c) catches it
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    h_gsp_fault = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "fault: a reported fault did not fail the flush");
    after_poison(ex, "fault", "gsp-rm reported a fault");
  }
  { // (verifier) a ring announcement that fails leaves staged work unannounced: every exec ring call poisons
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "ring: flush: %s", tinynv_last_error());
    h_fail_ring = 1;
    CHECK(tinynv_exec_reached(ex, ex->reserved) == -1, "ring: a failed announcement did not fail the query");
    after_poison(ex, "ring", "h_fail_ring");
  }
  { // ...the copy channel's query too (timeline.c), with the dedicated channel in use
    tinynv_exec_t *ex = fresh();
    ex->ce_route = 1;
    ex->ce_reserved = 1;
    h_fail_ring = 1;
    CHECK(tinynv_exec_reached_ce(ex, 1) == -1, "ringce: a failed announcement did not fail the query");
    ex->ce_route = 0;
    after_poison(ex, "ringce", "h_fail_ring");
  }
  { // (verifier, 2026-11-20: ceprobe2) a routed upload whose copy-channel submission fails - copy.c calls tinynv_submit
    // directly, with no poison of its own. The submit path latches itself broken (submit.c; this harness's stand-in
    // does the same), and the exec must refuse from there: before, idle returned 0 and the next upload and copy went on,
    // so a failed module load unmapped an image a stale copy on the ring could still write
    tinynv_exec_t *ex = fresh();
    static uint8_t ce_host[1 << 16] __attribute__((aligned(4096)));
    gpu->gsp.ce_copy_q.entries = 64; gpu->gsp.ce_ready = 1; gpu->gsp.ce_engine = 0xb;
    ex->ce_route = 1; ex->ce_cmd.va = 0x40000000ull; ex->ce_cmd.dma.va = ce_host; ex->ce_cmd.size = sizeof ce_host;
    ex->ce_reserved = 2; ex->ce_cmd_val[1] = 1; ex->ce_cmd_val[2] = 2; ex->ce_acq[0] = ex->ce_acq[1] = 2;
    uint64_t two = 2;
    memcpy(sem_host + 256, &two, 8);
    static uint8_t data[8192];
    CHECK(!tinynv_exec_upload(ex, 0x500000, data, sizeof data), "ce: control upload: %s", tinynv_last_error());
    h_fail_submit = 1;
    CHECK(tinynv_exec_upload(ex, 0x600000, data, sizeof data) == -1, "ce: the failed routed upload did not fail");
    CHECK(ex->poisoned, "ce: the exec is not poisoned when the failed routed upload returns");
    CHECK(tinynv_exec_idle(ex) == -1 && poisoned_says("idle"), "ce: idle after the failed routed upload says all is done");
    ex->ce_route = 0;
    after_poison(ex, "ce", "h_fail_submit");
    gpu->gsp.ce_copy_q.entries = 0; gpu->gsp.ce_ready = 0; gpu->gsp.ce_engine = 0;
  }
  { // the backstop: the gpu's submit path latched broken by a caller that did not poison (submit.c sets the latch on
    // any failure, whoever called it). Every exec entry turns it into a poison before touching anything
    tinynv_exec_t *ex = fresh();
    gpu->submit_broken = 1;
    snprintf(gpu->submit_why, sizeof gpu->submit_why, "test: latched by another caller");
    int before = count(EV_SUBMIT);
    after_poison(ex, "latch", "latched by another caller");
    CHECK(count(EV_SUBMIT) == before, "latch: %d submissions after the latch", count(EV_SUBMIT) - before);
  }
  { // (fix/rmalloc-0x56) a batch whose command space waits for the engine: the arena enters a piece last used by work
    // still running, inside batch_begin, and waits for it. That is the driver's own wait for its own batch, not an
    // abandoned one: the copy goes out, nothing is poisoned, and an unrelated stale error does not become a cause.
    tinynv_exec_t *ex = fresh();
    h_retire = 1;
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "lap: flush: %s", tinynv_last_error());
    uint64_t owed = ex->reserved;
    tinynv_fail("gsp-rm refused rpc 103 with result 0x56");   // what the boot's sensors_init leaves in the error slot
    h_enter_want = owed;
    pthread_t t;
    pthread_create(&t, NULL, land_later, NULL);
    int rc = tinynv_exec_copy(ex, 0x6000, 0x7000, 64);
    pthread_join(t, NULL);
    CHECK(rc == 0, "lap: a copy whose command space waited for the last lap failed: %s", tinynv_last_error());
    CHECK(!ex->poisoned, "lap: the exec is poisoned by its own arena wait: %s", ex->poison_why);
    CHECK(ex->batch_open == 0, "lap: %d batch(es) left open", ex->batch_open);
    CHECK(count(EV_COPY) == 1, "lap: %d copies reached the engine, not 1", count(EV_COPY));
    static uint32_t data[16];
    CHECK(!tinynv_exec_upload(ex, 0x5000, data, 16), "lap: a later upload is refused: %s", tinynv_last_error());
    h_retire = 0;
  }
  { // (fix/rmalloc-0x56) the command region comes round inside batch_begin: the arena flushes (tinynv_exec_flush) and
    // places again. The card's path: the first lap of the 512 KB region, on the first model's eighth token or so
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "wrap: flush: %s", tinynv_last_error());
    tinynv_fail("gsp-rm refused rpc 103 with result 0x56");   // the boot's leftover, as above
    h_place_wrap = 1;
    int rc = tinynv_exec_copy(ex, 0x6000, 0x7000, 64);
    CHECK(rc == 0, "wrap: a copy whose command space came round the region failed: %s", tinynv_last_error());
    CHECK(!ex->poisoned, "wrap: the exec is poisoned by its own arena flush: %s", ex->poison_why);
    CHECK(ex->batch_open == 0, "wrap: %d batch(es) left open", ex->batch_open);
    CHECK(count(EV_COPY) == 1, "wrap: %d copies reached the engine, not 1", count(EV_COPY));
    launch(ex, 0xB000);
    CHECK(!tinynv_exec_flush(ex) && !tinynv_exec_wait(ex, ex->reserved, 1.0), "wrap: later work is refused: %s",
          tinynv_last_error());
  }
  { // ...and command space that cannot be had at all still poisons, by name, at the failure: batch_begin had already
    // claimed the CE need and acquires its submit would have made true
    tinynv_exec_t *ex = fresh();
    h_place_wrap = 3;
    CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1, "nospace: a copy with no command space did not fail");
    CHECK(ex->poisoned && strstr(ex->poison_why, "command space"), "nospace: not poisoned by name at the failure (%s)",
          ex->poisoned ? ex->poison_why : "not poisoned");
    CHECK(ex->batch_open == 0, "nospace: %d batch(es) counted open", ex->batch_open);
    after_poison(ex, "nospace", "region holds");
  }
  { // An abandoned batch does not establish which earlier thread-local error caused it.
    tinynv_exec_t *ex = fresh();
    tinynv_fail("unrelated stale sentinel");
    ex->batch_open = 1;
    CHECK(tinynv_exec_idle(ex) == -1 && ex->poisoned, "abandoned: the exec must be poisoned");
    CHECK(!strstr(ex->poison_why, "unrelated stale sentinel"), "abandoned: unrelated error was quoted as its cause: %s", ex->poison_why);
  }
  { // the control: nothing failed, nothing is poisoned
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "control: flush: %s", tinynv_last_error());
    CHECK(!tinynv_exec_wait(ex, ex->reserved, 1.0), "control: wait: %s", tinynv_last_error());
    static uint32_t data[16];
    CHECK(!tinynv_exec_upload(ex, 0x5000, data, 16), "control: an upload with nothing failed is refused: %s", tinynv_last_error());
  }
  printf(fails ? "%d of %d checks failed\n" : "exec poison: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
