// Written for module D (D-H5, and D-H3's exec half)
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

static void arm_base(void) {
  {
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    launch(ex, 0xB000);
    h_fail_launch = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "flush: a refused launch method did not fail the flush");
    after_poison(ex, "flush", "h_fail_launch");
  }
  {
    tinynv_exec_t *ex = fresh();
    h_fail_copy = 1;
    CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1, "copy: a refused copy method did not fail the copy");
    after_poison(ex, "copy", "h_fail_copy");
  }
  {
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    h_fail_submit = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "submit: a submit that did not land did not fail the flush");
    after_poison(ex, "submit", "h_fail_submit");
  }
  {

    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    h_gsp_fault = 1;
    CHECK(tinynv_exec_flush(ex) == -1, "fault: a reported fault did not fail the flush");
    after_poison(ex, "fault", "gsp-rm reported a fault");
  }
  {
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "ring: flush: %s", tinynv_last_error());
    h_fail_ring = 1;
    CHECK(tinynv_exec_reached(ex, ex->reserved) == -1, "ring: a failed announcement did not fail the query");
    after_poison(ex, "ring", "h_fail_ring");
  }
  {
    tinynv_exec_t *ex = fresh();
    ex->ce_route = 1;
    ex->ce_reserved = 1;
    h_fail_ring = 1;
    CHECK(tinynv_exec_reached_ce(ex, 1) == -1, "ringce: a failed announcement did not fail the query");
    ex->ce_route = 0;
    after_poison(ex, "ringce", "h_fail_ring");
  }
  {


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
  {

    tinynv_exec_t *ex = fresh();
    gpu->submit_broken = 1;
    snprintf(gpu->submit_why, sizeof gpu->submit_why, "test: latched by another caller");
    int before = count(EV_SUBMIT);
    after_poison(ex, "latch", "latched by another caller");
    CHECK(count(EV_SUBMIT) == before, "latch: %d submissions after the latch", count(EV_SUBMIT) - before);
  }
  {


    tinynv_exec_t *ex = fresh();
    h_retire = 1;
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "lap: flush: %s", tinynv_last_error());
    uint64_t owed = ex->reserved;
    tinynv_fail("gsp-rm refused rpc 103 with result 0x56");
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
  {

    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "wrap: flush: %s", tinynv_last_error());
    tinynv_fail("gsp-rm refused rpc 103 with result 0x56");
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
  {

    tinynv_exec_t *ex = fresh();
    h_place_wrap = 3;
    CHECK(tinynv_exec_copy(ex, 0x6000, 0x7000, 64) == -1, "nospace: a copy with no command space did not fail");
    CHECK(ex->poisoned && strstr(ex->poison_why, "command space"), "nospace: not poisoned by name at the failure (%s)",
          ex->poisoned ? ex->poison_why : "not poisoned");
    CHECK(ex->batch_open == 0, "nospace: %d batch(es) counted open", ex->batch_open);
    after_poison(ex, "nospace", "region holds");
  }
  {
    tinynv_exec_t *ex = fresh();
    tinynv_fail("unrelated stale sentinel");
    ex->batch_open = 1;
    CHECK(tinynv_exec_idle(ex) == -1 && ex->poisoned, "abandoned: the exec must be poisoned");
    CHECK(!strstr(ex->poison_why, "unrelated stale sentinel"), "abandoned: unrelated error was quoted as its cause: %s", ex->poison_why);
  }
  {
    tinynv_exec_t *ex = fresh();
    launch(ex, 0xA000);
    CHECK(!tinynv_exec_flush(ex), "control: flush: %s", tinynv_last_error());
    CHECK(!tinynv_exec_wait(ex, ex->reserved, 1.0), "control: wait: %s", tinynv_last_error());
    static uint32_t data[16];
    CHECK(!tinynv_exec_upload(ex, 0x5000, data, 16), "control: an upload with nothing failed is refused: %s", tinynv_last_error());
  }
}

static void arm_staged(void) {
  tinynv_exec_t *ex = fresh();
  static uint8_t desc_shadow[4096], desc_mirror[4096];
  ex->arena_dma = 1;
  ex->region[0].shadow = desc_shadow; ex->region[0].mem.va = 0x18000000ull; ex->region[0].size = sizeof desc_shadow;
  ex->region[0].dirty_lo = 0; ex->region[0].dirty_hi = 256;
  ex->mirror.dma.va = desc_mirror; ex->mirror.va = 0x19000000ull; ex->mirror.size = sizeof desc_mirror;
  launch(ex, 0xA000);
  h_fail_launch = 1;
  CHECK(tinynv_exec_flush(ex) == -1 && ex->poisoned, "staged: the flush whose launch method was refused did not poison");
  CHECK(gpu->nstaged == 1, "staged: %d batches left staged, not the descriptor copy alone (the arm proves nothing)", gpu->nstaged);
  int rung = h_doorbells;
  tinynv_fail("unrelated stale sentinel");
  int r = tinynv_exec_reached(ex, ex->reserved);
  CHECK(r == -1 && poisoned_says("query"), "staged: a query on the poisoned exec returned %d", r);
  CHECK(strstr(tinynv_last_error(), "h_fail_launch") != NULL, "staged: the query's refusal does not carry the cause: %s",
        tinynv_last_error());
  CHECK(h_doorbells == rung, "staged: the query rang %d doorbell(s) for a batch staged before the poison", h_doorbells - rung);
  ex->ce_route = 1;
  ex->ce_reserved = 1;
  r = tinynv_exec_reached_ce(ex, 1);
  CHECK(r == -1 && poisoned_says("ce query"), "staged: a copy-channel query on the poisoned exec returned %d", r);
  CHECK(h_doorbells == rung, "staged: the copy-channel query rang %d doorbell(s)", h_doorbells - rung);
  CHECK(tinynv_exec_wait_ce(ex, 1, 1.0) == -1 && poisoned_says("ce wait") && h_doorbells == rung,
        "staged: a copy-channel wait on the poisoned exec rang %d doorbell(s)", h_doorbells - rung);
  CHECK(tinynv_exec_idle(ex) == -1 && h_doorbells == rung, "staged: idle on the poisoned exec rang %d doorbell(s)",
        h_doorbells - rung);
  ex->ce_route = 0;
  ex->ce_reserved = 0;
}

int main(int argc, char **argv) {
  const char *only = argc > 1 ? argv[1] : NULL;
  if (!only) arm_base();
  else if (!strcmp(only, "staged")) arm_staged();
  else { printf("unknown arm %s\n", only); return 2; }
  printf(fails ? "%d of %d checks failed\n" : "exec poison: all %d checks passed\n", fails ? fails : checks, checks);
  return fails ? 1 : 0;
}
