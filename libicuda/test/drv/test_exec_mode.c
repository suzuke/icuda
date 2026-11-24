// Ported from macuda 4dfe821 cuda-shim/libtinynv/test/test_exec_mode.c (phase 1b skeleton; libicuda/docs/port-status.md).


#include "exec.h"
#include "dev.h"
#include <stdio.h>
#include <string.h>

static int fails;


static int checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)


static const struct { const char *async, *sync; int want; const char *why; const char *what; } TABLE[] = {
  {NULL, NULL, 0, "the default",                "an unset environment is asynchronous - this is the shipping default"},
  {"",   "",   0, "the default",                "empty is not an answer, so it is still the default"},
  {"1",  NULL, 0, "TINYNV_ASYNC was asked for", "TINYNV_ASYNC=1, which every existing script and note still carries"},
  {"1",  "",   0, "TINYNV_ASYNC was asked for", "and it survives an empty TINYNV_SYNC beside it"},
  {NULL, "1",  1, "TINYNV_SYNC was asked for",  "TINYNV_SYNC=1 is the opt-out, and the whole point of keeping sync"},
  {NULL, "0",  0, "TINYNV_SYNC=0 was asked for","TINYNV_SYNC=0 is the other spelling of asking for async"},
  {"0",  NULL, 1, "TINYNV_ASYNC=0 was asked for","TINYNV_ASYNC=0 is the other spelling of asking for sync"},
  {"0",  "1",  1, "TINYNV_SYNC was asked for",  "both asking for sync is not a contradiction"},
  {"1",  "0",  0, "TINYNV_ASYNC was asked for", "both asking for async is not one either"},


  {"1",  "1",  1, "TINYNV_SYNC and TINYNV_ASYNC ask for opposite things; taking the synchronous path",
   "asking for both takes the synchronous path and says so"},
  {"0",  "0",  1, "TINYNV_SYNC and TINYNV_ASYNC ask for opposite things; taking the synchronous path",
   "refusing both is the same contradiction and is reported the same way"},


  {NULL, "yes", 1, "TINYNV_SYNC was asked for", "a non-numeric value is still an ask"},
  {NULL, "0x", 0, "TINYNV_SYNC=0 was asked for","and one starting with '0' is still off"},
};

int main(void) {
  for (size_t i = 0; i < sizeof(TABLE) / sizeof(*TABLE); i++) {
    const char *why = NULL;
    int got = tinynv_exec_sync_mode(TABLE[i].async, TABLE[i].sync, &why);
    CHECK(got == TABLE[i].want, "TINYNV_ASYNC=%s TINYNV_SYNC=%s submitted %s, expected %s (%s)",
          TABLE[i].async ? TABLE[i].async : "(unset)", TABLE[i].sync ? TABLE[i].sync : "(unset)",
          got ? "synchronously" : "asynchronously", TABLE[i].want ? "synchronously" : "asynchronously", TABLE[i].what);
    CHECK(why && !strcmp(why, TABLE[i].why), "TINYNV_ASYNC=%s TINYNV_SYNC=%s gave the reason \"%s\", expected \"%s\"",
          TABLE[i].async ? TABLE[i].async : "(unset)", TABLE[i].sync ? TABLE[i].sync : "(unset)",
          why ? why : "(none)", TABLE[i].why);
  }


  struct { const char *e; int want; const char *what; } depths[] = {
    {NULL,   TINYNV_EXEC_CHAIN_DEFAULT, "unset chains as deep as the default"},
    {"",     TINYNV_EXEC_CHAIN_DEFAULT, "empty is the same as unset"},
    {"32",   32,                        "a value below the maximum is taken as written"},
    {"1",    1,                         "one launch a batch is allowed, and is how chaining is turned off"},
    {"0",    1,                         "zero is not a depth; it becomes one rather than a batch that never goes"},
    {"-5",   1,                         "and neither is a negative"},
    {"9999", TINYNV_EXEC_CHAIN_MAX,     "above the maximum is clamped, not refused: the array is sized at compile time"},
  };
  for (size_t i = 0; i < sizeof(depths) / sizeof(*depths); i++) {
    int got = tinynv_exec_chain_depth(depths[i].e);
    CHECK(got == depths[i].want, "TINYNV_CHAIN_DEPTH=%s chained %d deep, expected %d (%s)",
          depths[i].e ? depths[i].e : "(unset)", got, depths[i].want, depths[i].what);
  }
  CHECK(TINYNV_EXEC_CHAIN_DEFAULT == 128, "the default chain depth is %d, and the fast path wants 128",
        TINYNV_EXEC_CHAIN_DEFAULT);

  struct { const char *e; int vram, want; const char *why; const char *what; } dma[] = {
    {NULL, 1, 1, "the default",            "unset delivers by copy engine, which is the whole of the fast path"},
    {"",   1, 1, "the default",            "empty is the same as unset"},
    {"1",  1, 1, "TINYNV_ARENA_DMA was asked for", "asking for it is still an ask, and says so"},
    {"0",  1, 0, "TINYNV_ARENA_DMA=0 was asked for", "zero is the way back to writing across the link"},
    {"0x", 1, 0, "TINYNV_ARENA_DMA=0 was asked for", "anything starting with zero is off, as the other knobs read it"},
    {NULL, 0, 0, "the arena is in host memory, so there is nothing to deliver",
     "host memory forces it off with a reason, rather than being corrected afterwards"},
    {"1",  0, 0, "the arena is in host memory, so there is nothing to deliver",
     "and asking for it there does not override that"},
  };
  for (size_t i = 0; i < sizeof(dma) / sizeof(*dma); i++) {
    const char *why = NULL;
    int got = tinynv_exec_arena_dma(dma[i].e, dma[i].vram, &why);
    CHECK(got == dma[i].want, "TINYNV_ARENA_DMA=%s with the arena in %s delivered %s, expected %s (%s)",
          dma[i].e ? dma[i].e : "(unset)", dma[i].vram ? "video memory" : "host memory",
          got ? "by copy engine" : "across the link", dma[i].want ? "by copy engine" : "across the link", dma[i].what);
    CHECK(why && !strcmp(why, dma[i].why), "TINYNV_ARENA_DMA=%s gave the reason \"%s\", expected \"%s\"",
          dma[i].e ? dma[i].e : "(unset)", why ? why : "(none)", dma[i].why);
  }


  {
    static const struct { const char *e; int want; const char *what; } tails[] = {
      {NULL, 1, "unset: only the chain's tail releases, the default since 2026-09-19 and the path a decode takes"},
      {"", 1, "empty: same as unset"},
      {"0", 0, "explicitly off: every descriptor releases, the setting that can locate a stall inside a chain"},
      {"1", 1, "asked for: the tail only"},
    };
    for (size_t i = 0; i < sizeof(tails) / sizeof(*tails); i++) {
      int got = tinynv_exec_tail_release(tails[i].e);
      CHECK(got == tails[i].want, "TINYNV_TAIL_RELEASE=%s attached the release to %s, expected %s (%s)",
            tails[i].e ? tails[i].e : "(unset)", got ? "the tail only" : "every descriptor",
            tails[i].want ? "the tail only" : "every descriptor", tails[i].what);
    }
    CHECK(tinynv_exec_tail_release(NULL) == 1,
          "the default changed: the flush-time tail release is no longer the one a decode executes, so whatever the "
          "profile stamps must move with it - and the delta path's per-token identity of descriptors goes with it");
  }


  {
    static const struct { const char *d, *r; int want_d, want_r; const char *what; } deltas[] = {
      {NULL, NULL, 0, 0, "an empty environment sends the full copy - the shipping default since 2026-10-15"},
      {"", "", 0, 0, "empty is not an answer either way"},
      {"1", "1", 1, 1, "both asked for"},
      {"0", NULL, 0, 0, "delivery off takes the rewind with it"},
      {"0", "1", 0, 0, "the rewind cannot be asked for without delivery"},
      {"1", NULL, 1, 1, "delivery opted back in brings the rewind with it"},
      {"1", "0", 1, 0, "delivery without the rewind: allowed, and the startup line warns it is the measured loss"},
      {NULL, "0", 0, 0, "the rewind alone turned off, with delivery already off by default"},
    };
    for (size_t i = 0; i < sizeof(deltas) / sizeof(*deltas); i++) {
      int d = tinynv_exec_delta_delivery(deltas[i].d), r = tinynv_exec_delta_rewind(d, deltas[i].r);
      CHECK(d == deltas[i].want_d && r == deltas[i].want_r,
            "TINYNV_DELTA_DELIVERY=%s TINYNV_DELTA_REWIND=%s resolved to delivery %d rewind %d, expected %d %d (%s)",
            deltas[i].d ? deltas[i].d : "(unset)", deltas[i].r ? deltas[i].r : "(unset)", d, r, deltas[i].want_d,
            deltas[i].want_r, deltas[i].what);
    }
    CHECK(tinynv_exec_delta_delivery(NULL) == 0 && tinynv_exec_delta_delivery("1") == 1 && tinynv_exec_delta_rewind(1, NULL) == 1 &&
          tinynv_exec_tail_release(NULL) == 1,
          "delta delivery is no longer off by default (2026-10-15: on cost 25%% of the split decode), or =1 no longer opts in");
  }


  {
    static const struct { const char *e; int want; } mb[] = {{NULL, TINYNV_QMD_MEMBAR_NONE}, {"", TINYNV_QMD_MEMBAR_NONE}, {"sys", TINYNV_QMD_MEMBAR_SYS},
                                                             {"gpu", TINYNV_QMD_MEMBAR_GPU}, {"none", TINYNV_QMD_MEMBAR_NONE}, {"1", TINYNV_QMD_MEMBAR_NONE}, {"GPU", TINYNV_QMD_MEMBAR_NONE}};
    for (size_t i = 0; i < sizeof(mb) / sizeof(*mb); i++)
      CHECK(tinynv_exec_qmd_membar(mb[i].e) == mb[i].want, "TINYNV_QMD_MEMBAR=%s gave %d, expected %d", mb[i].e ? mb[i].e : "(unset)",
            tinynv_exec_qmd_membar(mb[i].e), mb[i].want);
    static const struct { const char *e; int want; } inv[] = {{NULL, TINYNV_QMD_INVALIDATE_ALL}, {"", TINYNV_QMD_INVALIDATE_ALL}, {"all", TINYNV_QMD_INVALIDATE_ALL},
                                                              {"cb0", TINYNV_QMD_INVALIDATE_CB0}, {"none", TINYNV_QMD_INVALIDATE_NONE}, {"0", TINYNV_QMD_INVALIDATE_ALL}};
    for (size_t i = 0; i < sizeof(inv) / sizeof(*inv); i++)
      CHECK(tinynv_exec_qmd_invalidate(inv[i].e) == inv[i].want, "TINYNV_QMD_INVALIDATE=%s gave %d, expected %d",
            inv[i].e ? inv[i].e : "(unset)", tinynv_exec_qmd_invalidate(inv[i].e), inv[i].want);
    CHECK(tinynv_exec_qmd_membar(NULL) == TINYNV_QMD_MEMBAR_NONE && tinynv_exec_qmd_invalidate(NULL) == TINYNV_QMD_INVALIDATE_ALL,
          "the defaults moved: no barrier on non-releasing descriptors (2026-09-19, +3%% dense) and the oracle's invalidates");
  }


  {
    static const struct { const char *e; uint32_t want; } im[] = {{NULL, TINYNV_INLINE_MAX}, {"", TINYNV_INLINE_MAX}, {"4096", 4096},
                                                                   {"8192", 8192}, {"8193", 8192}, {"3", TINYNV_INLINE_MAX},
                                                                   {"abc", TINYNV_INLINE_MAX}, {"0", TINYNV_INLINE_MAX},
                                                                   {"32764", 32764}, {"65536", TINYNV_INLINE_MAX}};
    for (size_t i = 0; i < sizeof(im) / sizeof(*im); i++)
      CHECK(tinynv_exec_inline_max(im[i].e) == im[i].want, "TINYNV_INLINE_MAX=%s gave %u, expected %u",
            im[i].e ? im[i].e : "(unset)", tinynv_exec_inline_max(im[i].e), im[i].want);
    CHECK(tinynv_exec_inline_max(NULL) == TINYNV_INLINE_MAX && TINYNV_INLINE_MAX == 32764,
          "the inline-upload default moved from the 32,764-byte per-call ceiling (2026-09-19, +2.3%% MoE)");
  }


  {
    static const struct { const char *e; int want; } kp[] = {{NULL, 0}, {"", 0}, {"0", 0}, {"1", 1}, {"yes", 1}};
    for (size_t i = 0; i < sizeof(kp) / sizeof(*kp); i++)
      CHECK(tinynv_exec_kernel_profile(kp[i].e) == kp[i].want, "TINYNV_KERNEL_PROFILE=%s resolved the wrong way",
            kp[i].e ? kp[i].e : "(unset)");
    CHECK(tinynv_exec_kernel_profile(NULL) == 0, "the kernel profile is a measurement and must be off unless asked");
    static const struct { const char *e; int want; } ks[] = {{NULL, 4}, {"", 4}, {"0", 0}, {"12", 12}, {"-3", 4}, {"x", 0}};
    for (size_t i = 0; i < sizeof(ks) / sizeof(*ks); i++)
      CHECK(tinynv_exec_kernel_profile_skip(ks[i].e) == ks[i].want, "TINYNV_KERNEL_PROFILE_SKIP=%s gave %d, expected %d",
            ks[i].e ? ks[i].e : "(unset)", tinynv_exec_kernel_profile_skip(ks[i].e), ks[i].want);
    static const struct { const char *m, *want; } nm[] = {
        {"_Z13mul_mat_vec_qIL9ggml_type12ELi1ELi1EEvPKvS2_PKiPfiiiiiiiiiiii", "mul_mat_vec_q<(ggml_type)12, 1, 1>"},
        {"_Z12rms_norm_f32ILi1024EEvPKfPfiiiiiiiii", "rms_norm_f32<1024>"},
        {"_Z11k_bin_bcastIXadL_Z6op_addffEEfffEvPKT0_PKT1_PT2_iiii", "k_bin_bcast<...>"},
        {"_Z22quantize_mmq_q8_1_cudaILb1EEvPKfPKiPvxxxxxx", "quantize_mmq_q8_1_cuda<true>"},
        {"_Z8soft_maxILb0ELi32EEvPKfS1_Pfiiffi", "soft_max<false, 32>"},
        {"_Z3fooIL9ggml_type2ELS_14EEv", "foo<(ggml_type)2, (ggml_type)14>"},
        {"_Z3barILin1EEv", "bar<-1>"},
        {"_ZN2ns6kernelEv", "ns::kernel"},
        {"_Z7k_scalePfS_fi", "k_scale"},
        {"copy1d", "copy1d"},
        {"_Z99x", "..."},
        {NULL, "?"}};
    for (size_t i = 0; i < sizeof(nm) / sizeof(*nm); i++) {
      char out[112];
      tinynv_kernel_short_name(nm[i].m, out, sizeof(out));
      CHECK(!strcmp(out, nm[i].want), "%s read as \"%s\", expected \"%s\"", nm[i].m ? nm[i].m : "(null)", out, nm[i].want);
    }
    { char small[8]; tinynv_kernel_short_name("_Z13mul_mat_vec_qILi1EEv", small, sizeof(small));
      CHECK(strlen(small) == 7 && !strncmp(small, "mul_mat", 7), "a short buffer is filled and terminated, got \"%s\"", small); }
  }


  {
    static const struct { const char *e; int want; } dl[] = {{NULL, 0}, {"", 0}, {"0", 0}, {"1", 1}};
    for (size_t i = 0; i < sizeof(dl) / sizeof(*dl); i++)
      CHECK(tinynv_exec_download_sync_first(dl[i].e) == dl[i].want,
            "TINYNV_DOWNLOAD_SYNC_FIRST=%s resolved the wrong way", dl[i].e ? dl[i].e : "(unset)");
    CHECK(tinynv_exec_download_sync_first(NULL) == 0, "a download still issues its copy before draining, by default");
  }


  {
    static const struct { const char *e; int want; } ka[] = {{NULL, 0}, {"", 0}, {"0", 0}, {"1", 1}};
    for (size_t i = 0; i < sizeof(ka) / sizeof(*ka); i++)
      CHECK(tinynv_exec_keepalive(ka[i].e) == ka[i].want, "TINYNV_KEEPALIVE=%s resolved the wrong way", ka[i].e ? ka[i].e : "(unset)");
    static const struct { const char *e; unsigned want; } kus[] = {{NULL, 2000}, {"", 2000}, {"500", 500}, {"10", 2000}, {"abc", 2000}, {"99999", 20000}};
    for (size_t i = 0; i < sizeof(kus) / sizeof(*kus); i++)
      CHECK(tinynv_exec_keepalive_us(kus[i].e) == kus[i].want, "TINYNV_KEEPALIVE_US=%s gave %u, expected %u",
            kus[i].e ? kus[i].e : "(unset)", tinynv_exec_keepalive_us(kus[i].e), kus[i].want);
    static const struct { const char *e; unsigned want; } kmin[] = {{NULL, 64}, {"", 64}, {"0", 0}, {"1024", 1024}, {"-5", 64}, {"x", 0}};
    for (size_t i = 0; i < sizeof(kmin) / sizeof(*kmin); i++)
      CHECK(tinynv_exec_keepalive_min_kb(kmin[i].e) == kmin[i].want, "TINYNV_KEEPALIVE_MIN_KB=%s gave %u, expected %u",
            kmin[i].e ? kmin[i].e : "(unset)", tinynv_exec_keepalive_min_kb(kmin[i].e), kmin[i].want);
    CHECK(tinynv_exec_keepalive(NULL) == 0, "the keep-alive is unmeasured and must be off unless asked");
    CHECK(tinynv_exec_ring_async(NULL) == 0 && tinynv_exec_ring_async("1") == 1 && tinynv_exec_ring_async("0") == 0,
          "the pipelined announcement is unmeasured and must be off unless asked");
    CHECK(tinynv_exec_graph_resident(NULL) == 0 && tinynv_exec_graph_resident("1") == 1, "resident recordings are unmeasured and must be off unless asked");
    CHECK(tinynv_exec_dtod_via_compute(NULL) == 1 && tinynv_exec_dtod_via_compute("") == 1 && tinynv_exec_dtod_via_compute("0") == 0,
          "device-to-device copies go by kernel by default since 2026-09-19 (+30%% on a Mamba hybrid); =0 is the way back");
  }


  {
    static const struct { const char *e; int want; } inl[] = {{NULL, 1}, {"", 1}, {"0", 0}, {"1", 1}};
    for (size_t i = 0; i < sizeof(inl) / sizeof(*inl); i++)
      CHECK(tinynv_exec_inline_upload_mode(inl[i].e) == inl[i].want,
            "TINYNV_INLINE_UPLOAD=%s resolved the wrong way", inl[i].e ? inl[i].e : "(unset)");
    CHECK(tinynv_exec_inline_upload_mode(NULL) == 1,
          "small copies no longer ride in the pushbuffer by default. That is a single-stream regression, and if it is "
          "a response to corruption then c48a35e's ordering fix has been undone rather than this knob being wrong");
    CHECK(tinynv_exec_inline_upload_mode("0") == 0, "there is no way back to the copy engine");
  }


  {
    static const struct { const char *e; unsigned want; } sc[] = {{NULL, 0}, {"", 0}, {"0", 0}, {"2", 2}, {"-3", 0}};
    for (size_t i = 0; i < sizeof(sc) / sizeof(*sc); i++)
      CHECK(tinynv_exec_short_chain(sc[i].e) == sc[i].want, "TINYNV_SHORT_FIRST_CHAIN=%s gave %u, expected %u",
            sc[i].e ? sc[i].e : "(unset)", tinynv_exec_short_chain(sc[i].e), sc[i].want);
    CHECK(tinynv_exec_short_chain(NULL) == 0, "the first chain after a standstill is shortened by default, which is a "
                                              "chain's overhead a token for a benefit no card has confirmed");
  }


  {
    static const struct { const char *e; unsigned want; } pe[] = {
      {NULL, 16}, {"", 16}, {"1", 1}, {"64", 64}, {"0", 1}, {"-4", 1}, {"100000", TINYNV_INLINE_PEND_CAP_N}};
    for (size_t i = 0; i < sizeof(pe) / sizeof(*pe); i++)
      CHECK(tinynv_exec_pend_entries(pe[i].e) == pe[i].want, "TINYNV_INLINE_PEND=%s gave %u, expected %u",
            pe[i].e ? pe[i].e : "(unset)", tinynv_exec_pend_entries(pe[i].e), pe[i].want);
    CHECK(tinynv_exec_pend_entries(NULL) == 16, "the held-list default moved without a measurement saying so");
  }

  if (checks < TINYNV_MODE_CHECKS) {
    printf("  FAIL: %d checks ran but this file has %d CHECK sites - a block was skipped\n", checks,
           TINYNV_MODE_CHECKS);
    fails++;
  }
  printf("submission mode: %zu environments resolved, the unset one asynchronously; TINYNV_SYNC=1 is the way back\n",
         sizeof(TABLE) / sizeof(*TABLE));
  printf("defaults with no environment at all: chaining %d deep, descriptors delivered by the copy engine; "
         "%zu depths and %zu delivery cases resolved\n", tinynv_exec_chain_depth(NULL),
         sizeof(depths) / sizeof(*depths), sizeof(dma) / sizeof(*dma));


  {
    tinynv_exec_t empty;
    memset(&empty, 0, sizeof(empty));
    CHECK(tinynv_exec_idle(&empty) != 0, "idling an exec that was never initialised was reported as success");
    CHECK(tinynv_exec_idle(NULL) != 0, "idling a NULL exec was reported as success");
  }
  printf("  an exec that was never initialised refuses to idle instead of faulting inside the teardown\n");


  {
    static const struct { uint32_t wpr2; const char *sr, *ul; int cot, want; const char *what; } rr[] = {
      {0x07f49000u, NULL, NULL, 1, 1, "firmware resident on a chain-of-trust card resets"},
      {0x07f49000u, "0", "1", 0, 1, "firmware resident resets whatever the knobs say - gsp-rm cannot boot over it"},
      {0xffffffffu, NULL, NULL, 1, 0, "all ones never resets (the window is not decoding)"},
      {0xffffffffu, "1", NULL, 1, 0, "all ones never resets even when a reset is asked for"},
      {0, NULL, NULL, 1, 1, "a genuine zero on a chain-of-trust card resets - the card a previous owner left"},
      {0, NULL, NULL, 0, 0, "a genuine zero on a VBIOS-boot card opens cold - it unloads at exit by default"},
      {0, NULL, "1", 1, 0, "a genuine zero under TINYNV_UNLOAD=1 opens cold - that board's reset does not come back"},
      {0, NULL, "0", 1, 1, "TINYNV_UNLOAD=0 is not the cold-open flow"},
      {0, "0", NULL, 1, 0, "TINYNV_START_RESET=0 restores the old rule"},
      {0, "1", "1", 0, 1, "TINYNV_START_RESET=1 forces the reset over both the knob and the family"},
      {0, "", NULL, 1, 1, "an empty TINYNV_START_RESET is not an answer"},
    };
    for (size_t i = 0; i < sizeof(rr) / sizeof(*rr); i++) {
      int got = tinynv_dev_start_reset_rule(rr[i].wpr2, rr[i].sr, rr[i].ul, rr[i].cot);
      CHECK(got == rr[i].want, "start reset for WPR2 %#x, TINYNV_START_RESET=%s, TINYNV_UNLOAD=%s, chain of trust %d: got %d, "
            "want %d (%s)", rr[i].wpr2, rr[i].sr ? rr[i].sr : "(unset)", rr[i].ul ? rr[i].ul : "(unset)", rr[i].cot, got,
            rr[i].want, rr[i].what);
    }
  }
  printf("  start reset: a card a previous owner left resets, a card our own run unloaded opens cold\n");


  printf("test_exec_mode: %d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
