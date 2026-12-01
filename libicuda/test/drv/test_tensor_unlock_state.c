// SPDX-License-Identifier: GPL-2.0-only
// From physicsdolphin/nv-uefi-unlocker
#include "tensor_unlock_state.h"
#include "tensor_unlock.h"
#include "gpu.h"
#include <string.h>
#include <stdio.h>

static int checks, failures;
#define CHECK(expr, label) do { checks++; if (!(expr)) { failures++; printf("FAIL: %s\n", label); } } while (0)

int main(void) {
  CHECK(tinynv_feat_block_responds(0x51000104), "cold FEAT witness responds");
  CHECK(tinynv_feat_block_responds(0x88888888), "unlocked FEAT witness responds");
  CHECK(!tinynv_feat_block_responds(UINT32_MAX), "all-ones FEAT witness rejected");
  CHECK(!tinynv_feat_block_responds(TINYNV_FEAT_BADF), "BADF FEAT witness rejected");
  CHECK(tinynv_feat_block_responds(0), "zero FEAT witness responds");

  CHECK(tinynv_tensor_poll_status(0xffffff8f, 0x51000104, 0, 0) == TINYNV_TENSOR_POLL_WAIT,
        "closed PLM continues polling");
  CHECK(tinynv_tensor_poll_status(UINT32_MAX, 0x51000104, 0, 0) == TINYNV_TENSOR_POLL_OPEN,
        "open PLM wins on final read");
  CHECK(tinynv_tensor_poll_status(TINYNV_FEAT_BADF, 0x51000104, 0, 0) == TINYNV_TENSOR_POLL_FEAT_UNREADABLE,
        "BADF PLM is not mistaken for an open gate");
  CHECK(tinynv_tensor_poll_status(0xffffff8f, UINT32_MAX, 0, 0) == TINYNV_TENSOR_POLL_FEAT_UNREADABLE,
        "unreadable witness rejects all-ones PLM");
  CHECK(tinynv_tensor_poll_status(0xffffff8f, 0x51000104, 1, 0) == TINYNV_TENSOR_POLL_HALTED,
        "halted booter fails before timeout");
  CHECK(tinynv_tensor_poll_status(0xffffff8f, 0x51000104, 0, 1) == TINYNV_TENSOR_POLL_TIMEOUT,
        "closed PLM expires at deadline");
  CHECK(tinynv_tensor_poll_status(UINT32_MAX, UINT32_MAX, 0, 1) == TINYNV_TENSOR_POLL_FEAT_UNREADABLE,
        "unreadable MMIO is not accepted at deadline");
  CHECK(tinynv_tensor_poll_status(0xffffff8f, 0x51000104, 1, 1) == TINYNV_TENSOR_POLL_HALTED,
        "halted takes priority over timeout");
  CHECK(tinynv_tensor_poll_status(UINT32_MAX, 0x51000104, 1, 0) == TINYNV_TENSOR_POLL_OPEN,
        "open PLM takes priority over halted");

  CHECK(tinynv_tensor_selectors_match(0x88888888, 8, 0x88888888, 8, 0), "unlock selectors/readout accepted");
  CHECK(tinynv_tensor_selectors_match(0, 0, 0, 0, 0x00400080), "disabled selectors/fused readout accepted");
  CHECK(!tinynv_tensor_selectors_match(0x88888888, 8, 0x88888888, 0, 0), "SS1 readback mismatch rejected");
  CHECK(!tinynv_tensor_selectors_match(0, 0, 0x88888888, 0, 0x00400080), "SS0 readback mismatch rejected");
  CHECK(!tinynv_tensor_selectors_match(0, 0, 0, 0, UINT32_MAX), "unreadable readout rejected");
  CHECK(!tinynv_tensor_selectors_match(0, 0, 0, 0, TINYNV_FEAT_BADF), "BADF readout rejected");

  CHECK(tinynv_tensor_plm_restore_matches(0xffffffef, 0xffffffef), "unchanged PLM accepted");
  CHECK(tinynv_tensor_plm_restore_matches(0xffffff8f, 0xffffffef), "observed GA106 sticky PLM accepted");
  CHECK(!tinynv_tensor_plm_restore_matches(0xffffff8f, 0xffffffff), "unexpected open PLM rejected");
  CHECK(!tinynv_tensor_plm_restore_matches(0xffffffef, 0xffffff8f), "unexpectedly closed PLM rejected");
  CHECK(!tinynv_tensor_plm_restore_matches(0xffffff8f, TINYNV_FEAT_BADF), "BADF PLM readback rejected");
  CHECK(tinynv_tensor_plm_restore_matches(UINT32_MAX, UINT32_MAX), "already-open PLM stays open");

  {
    uint64_t one[16], split[16];
    for (int i = 0; i < 16; i++) { one[i] = 0x80000000ull + i * 0x1000ull; split[i] = one[i] + (i >= 8 ? 0x100000ull : 0); }
    CHECK(tinynv_tensor_pages_contiguous(one, 16, 0xFA00, 0x1000), "one contiguous V67 range accepted");
    CHECK(!tinynv_tensor_pages_contiguous(split, 16, 0xFA00, 0x1000), "two-segment V67 range rejected");
    CHECK(!tinynv_tensor_pages_contiguous(one, 15, 0xFA00, 0x1000), "too few pages for V67 rejected");
    CHECK(!tinynv_tensor_pages_contiguous(NULL, 16, 0xFA00, 0x1000), "missing page list rejected");
    CHECK(tinynv_tensor_pages_contiguous(one, 1, 0x1000, 0x1000), "single page accepted");
  }

  CHECK(tinynv_tensor_retry_after_reset(1, 1, 1, 3), "pending transaction retries before limit");
  CHECK(!tinynv_tensor_retry_after_reset(1, 1, 3, 3), "pending transaction stops at limit");
  CHECK(!tinynv_tensor_retry_after_reset(1, 0, 1, 3), "non-retryable failure stops");
  CHECK(!tinynv_tensor_retry_after_reset(0, 1, 1, 3), "no pending transaction does not retry");

  {
    static tinynv_gpu_t g;
    memset(&g, 0, sizeof g);
    g.tensor.pending = 1; g.tensor.retry = 1;
    g.tensor.verify_after_reset = 1; g.tensor.expected_ss0 = 0x88888888u; g.tensor.expected_ss1 = 8u;
    tinynv_tensor_cleanup(&g);
    CHECK(!g.tensor.pending && !g.tensor.retry, "cleanup ends the transaction");
    CHECK(g.tensor.verify_after_reset && g.tensor.expected_ss0 == 0x88888888u && g.tensor.expected_ss1 == 8u,
          "cleanup between attempts keeps the selector check for the next boot");
  }

  printf("tensor unlock state: %d checks, %d failure(s)\n", checks, failures);
  return failures ? 1 : 0;
}
