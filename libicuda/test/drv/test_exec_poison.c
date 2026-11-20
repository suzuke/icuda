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
#include "exec_harness.h"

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
