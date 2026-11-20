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
