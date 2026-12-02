# Tensor Unlock Module Audit

Audited: 2026-11-25
Files:
- `libicuda/src/bringup/tensor_unlock.c` (356 lines)
- `libicuda/src/bringup/tensor_unlock.h` (13 lines)
- `libicuda/src/bringup/tensor_unlock_state.h` (47 lines)
- `libicuda/test/drv/test_tensor_unlock_state.c` (50 lines)

Supporting context reviewed:
- `libicuda/src/bringup/flcn.h`, `flcn.c` (call site at line 370)
- `libicuda/src/bringup/mmu.h`, `mmu.c` (boot_mem alloc/free)
- `libicuda/src/bringup/dev.h`, `dev.c` (tinynv_rd32, tinynv_wr32)
- `libicuda/src/drv/nv_io.h` (nv_rd32, nv_dead, nv_live)
- `libicuda/src/drv/err.c` (tinynv_fail, tinynv_io_fail)
- `libicuda/src/exec/gpu.h`, `gpu.c` (tensor struct, retry loop, cleanup calls)
- `libicuda/src/bringup/gsp.h` (wpr_meta)
- `libicuda/src/drv/nv_structs.h` (tinynv_wpr_meta_t)
- `libicuda/src/drv/tensor_cut.h` (non-ICUDA_TENSOR_UNLOCK build path)

Auditor: Claude Opus (security-executor, fresh context)

## Summary

The tensor_unlock module is well-structured with consistent error handling and careful transport validation. No critical findings -- the code is fail-closed on every error path examined and buffer arithmetic is provably in-bounds. Initial findings: 0 critical, 2 high, 3 medium, 2 low (reclassified informational), 3 informational. All 5 actionable findings (TU-H1, TU-H2, TU-M1, TU-M2, TU-M3) have been FIXED. Four new test cases added for edge cases identified during the audit.

## Findings

### [High] TU-H1: TOCTOU gap in PLM poll loop -- single-register transport corruption can mimic "PLM open"

- **File**: `tensor_unlock.c:191-198`
- **Description**: The poll loop reads three registers (cpuctl, plm, witness) between two nv_dead() checks. The nv_dead() function tests the device's latched state, which is set by tinynv_io_fail when icd_rd32 returns a non-OK status. However, Thunderbolt transport can corrupt a single read's payload without the icd transport layer detecting the error (data integrity errors vs session-level errors). If the PLM read at line 193 returns 0xFFFFFFFF due to data corruption while the witness read at line 194 returns a valid value, tinynv_tensor_poll_status() will return TINYNV_TENSOR_POLL_OPEN. The nv_dead() check at line 195 passes because the device state was never latched. The code then proceeds to write selectors as if the PLM gate were truly open.
- **Impact**: False PLM-open detection causes the code to skip the exploit fire and jump to write_selectors. If the PLM is actually closed, the selector writes will silently fail (the hardware ignores writes when PLM is closed) and the subsequent readback verification at line 319-331 should catch the mismatch. The practical risk is therefore a confusing failure mode rather than data corruption, because the verification step provides a second safety net. However, if the hardware returns stale cached values on readback (a known eGPU behavior), selectors could appear written when they were not.
- **Recommendation**: Read PLM twice in the poll loop and require both reads to agree before declaring OPEN. Alternatively, after detecting OPEN, re-read PLM once more to confirm: `if (poll == TINYNV_TENSOR_POLL_OPEN) { uint32_t plm2 = tinynv_rd32(d, FEAT_OVR_PLM); if (plm2 != UINT32_MAX) { poll = TINYNV_TENSOR_POLL_WAIT; continue; } }`. This adds negligible latency to the already-polling loop.
- **Status**: FIXED — PLM confirmation re-read added after OPEN detection; a spurious 0xFFFFFFFF is retried.

### [High] TU-H2: Missing transport checks during fire_v67 MMIO write burst (lines 122-184)

- **File**: `tensor_unlock.c:122-184`
- **Description**: Between the falcon reset at line 122 and the CPU start at line 184, fire_v67 performs approximately 20 MMIO writes (transcfg, DMA transfer setup, bootvec, mailbox registers, falcon control registers). There is no nv_dead() check anywhere in this sequence. If the transport fails partway through, tinynv_wr32 calls tinynv_io_fail which latches the device as LOST, but execution continues through the remaining writes since tinynv_wr32 returns void and no check is made. The DMA wait_reg calls at lines 140, 146, 158, 164 do check for timeout (which would catch a dead transport eventually), but the writes between wait_reg calls (lines 142-144, 169-174, 177-179) have no checks.
- **Impact**: If transport fails after IMEM DMA completes but before the bootvec/mailbox writes, the falcon could be started with incorrect boot parameters. The falcon has its own integrity checks (signature verification) that should reject bad parameters, but the failure mode is an obscure timeout rather than a clear error. The pending flag is set at line 119 before any of this, so cleanup will eventually happen, but the user sees a misleading 5-second timeout message rather than an immediate transport failure.
- **Recommendation**: Add a single `if (nv_dead(d->pci)) goto fail_img;` check after the DMEM DMA wait (line 165) and before the falcon parameter writes begin (before line 168). This catches the most likely failure window without adding latency to the DMA transfer inner loops. The DMA loops themselves are already protected by tinynv_wait_reg's internal timeout.
- **Status**: FIXED — `nv_dead()` check added after DMEM DMA wait, before falcon parameter writes.

### [Medium] TU-M1: PLM restore does not handle the case where exploit was fired but PLM was already re-closed by hardware

- **File**: `tensor_unlock.c:326`
- **Description**: Line 326 restores the original PLM value only if `did_exploit || plm != 0xffffffffu`. After a successful exploit fire, PLM is open (0xFFFFFFFF). The code writes the original pre-exploit PLM value back to close it. However, the PLM gate is controlled by hardware and may auto-close on certain events (thermal throttling, power state transitions). If the PLM auto-closes between the successful OPEN detection (line 198) and the selector write verification (line 319-328), the restore write at line 326 writes the original value to an already-closed gate. The tinynv_tensor_plm_restore_matches function at tensor_unlock_state.h:38-40 only accepts exact match or the specific GA106 sticky-bit exception (0xffffff8f -> 0xffffffef). An auto-closed PLM with a different value would trigger the rollback path.
- **Impact**: Spurious rollback failure on a valid selector write. The selectors may actually have been written correctly during the brief open window, but the PLM verification fails and the code attempts rollback. If the rollback also fails (the FEAT block may become unreadable during a power event), the user gets an alarming error message but no actual damage -- the selectors survive a cold reset per the code's design (verify_after_reset).
- **Recommendation**: Document this as a known benign failure mode in the error message. Consider re-reading the PLM immediately before restoring it, to detect auto-close and distinguish it from transport failure: if the PLM auto-closed to its original value, the restore write is unnecessary and can be skipped.
- **Status**: FIXED — PLM is re-read before restore; write is skipped if already at the target value.

### [Medium] TU-M2: tinynv_tensor_cleanup does not zero expected_ss0 / expected_ss1 / verify_after_reset

- **File**: `tensor_unlock.c:350-356`
- **Description**: tinynv_tensor_cleanup frees the payload and meta boot memory and clears `pending` and `retry`, but does not clear `verify_after_reset`, `expected_ss0`, or `expected_ss1`. After cleanup, if tensor_unlock is called again (e.g., on the retry path in gpu.c:75-86), verify_after_reset remains set from the previous attempt. If the previous attempt's expected values happen to differ from the current register state, the stale comparison at line 251 rejects the current state.
- **Impact**: False negative on retry: a valid selector state is rejected because it does not match the stale expectation from a prior (cleaned-up) attempt. The retry fails unnecessarily. This is mitigated by the fact that the retry loop in gpu.c calls unmake_boot (which calls tinynv_tensor_cleanup) and then re-enters tinynv_gpu_init_hw -> tinynv_flcn_init_hw -> tinynv_tensor_unlock, so the memset in gpu_open already zeroed the struct. However, this relies on gpu_open being called before each retry, which is not the case -- the retry loop in gpu.c:67-97 does not call gpu_open.
- **Recommendation**: Clear all tensor state fields in tinynv_tensor_cleanup: add `g->tensor.verify_after_reset = 0; g->tensor.expected_ss0 = 0; g->tensor.expected_ss1 = 0;`.
- **Status**: FIXED — all three fields cleared in tinynv_tensor_cleanup.
- **Update 2026-12-01 (branch card/tensor-unlock, before any iCuda card run)**: the fix is reverted. `unmake_boot`
  (`gpu.c:51`) calls `tinynv_tensor_cleanup` between the attempt that wrote the selectors and the next one, so clearing
  `verify_after_reset` there meant the selector check after the cold reset (`tensor_unlock.c`, the
  `verify_after_reset` branch) could never run; a selector change that did not survive the reset would have fired the
  exploit again on the next attempt instead of failing. The check consumes the flag, so it is not stale on a later
  attempt, and `tinynv_gpu_open` zeroes the struct. macuda's cleanup, the one run on the card on 2026-11-18, also kept
  the three fields. `test_tensor_unlock_state` now checks that cleanup keeps them.

### [Medium] TU-M3: getenv("TINYNV_TENSOR_UNLOCK") called twice without synchronization

- **File**: `tensor_unlock.c:222,228`
- **Description**: tinynv_tensor_option_check() at line 222 and tinynv_tensor_unlock() at line 228 both call getenv("TINYNV_TENSOR_UNLOCK") independently. getenv() is not reentrant and is not required to be thread-safe by POSIX if another thread calls setenv()/putenv(). Additionally, the env var could theoretically change between the two calls (e.g., if option_check passes in a precheck at gpu_open time and the actual unlock runs later). In practice, this codebase appears single-threaded during bringup (the call chain is flcn_init_hw -> tensor_unlock), and the env is read twice in the same function (line 228 reads it, line 230 calls option_check which reads it again), so the TOCTOU window is negligible.
- **Impact**: Low practical risk. A thread calling setenv concurrently could cause a use-after-free in glibc's getenv, but the bringup path is single-threaded.
- **Recommendation**: Cache the env var result at the start of tinynv_tensor_unlock and pass it to option_check, or call getenv once and validate in the same scope. This eliminates both the TOCTOU and the theoretical thread-safety concern.
- **Status**: FIXED — tinynv_tensor_unlock now validates inline from its single getenv call; tinynv_tensor_option_check kept for the precheck call site.

### [Low] TU-L1: readback buffer in select_stock_signature is on the stack (384 bytes)

- **File**: `tensor_unlock.c:101`
- **Description**: `uint8_t readback[STOCK_SIG_BYTES]` where STOCK_SIG_BYTES = 384. This is a moderate-sized stack allocation. The function is not recursive and the total stack frame is well under 1 KiB, so this is safe on all supported platforms (macOS default stack size is 8 MiB for the main thread and 512 KiB for secondary threads).
- **Impact**: None in current usage. Would only be a concern if the function were called from a deeply nested path or if STOCK_SIG_BYTES were increased.
- **Recommendation**: No action required. The 384-byte stack allocation is reasonable.
- **Status**: INFORMATIONAL (reclassified from Low -- no fix needed)

### [Low] TU-L2: tu_usleep ignores nanosleep remainder on signal interruption

- **File**: `tensor_unlock.c:17-20`
- **Description**: `nanosleep(&ts, NULL)` discards the remainder if interrupted by a signal. The sleep is 75 microseconds (line 203) used as a poll-loop delay. If a signal interrupts it, the loop iterates slightly early. Since the loop already re-checks the deadline via `tinynv_now_s() >= deadline`, an early wake is harmless.
- **Impact**: None. The loop is correctly deadline-driven, not sleep-count-driven.
- **Recommendation**: No action required. Document as a known characteristic if needed.
- **Status**: INFORMATIONAL (reclassified from Low -- no fix needed)

### [Informational] TU-I1: fuse version loop correctly handles raw == 0 and raw == UINT32_MAX

- **File**: `tensor_unlock.c:92-93`
- **Description**: The fuse version loop `for (uint32_t bits = raw; bits; bits >>= 1) ver++` counts the bit-width of `raw`. When raw == 0, the loop does not execute and ver stays 0, which passes the `ver >= STOCK_SIG_COUNT` check (0 < 2) and produces idx = 1. When raw == UINT32_MAX, ver becomes 32, which correctly triggers the early return at line 95-96. When raw is a transport-failure 0xFFFFFFFF, the nv_dead check at line 91 catches it because the transport layer latches the device as lost on any failed read. No integer overflow is possible since `bits` is `uint32_t` and the right-shift converges to zero.
- **Impact**: None. Verified correct.
- **Recommendation**: None.
- **Status**: OK

### [Informational] TU-I2: v67_patches[] offsets are all within V67_SIZE bounds

- **File**: `tensor_unlock.c:36-66`
- **Description**: All 19 patch entries have offsets ranging from 0x1100 to 0xF9EC. The maximum write end is 0xF9EC + 4 = 0xF9F0, which is below V67_SIZE (0xFA00 = 64000). The 4-byte fill loop at lines 60-61 writes `V67_SIZE / 4` times starting from offset 0, correctly filling the entire buffer. All memcpy calls in build_v67 write exactly 4 bytes and are provably in-bounds. The buffer is allocated via malloc(V67_SIZE) at line 278.
- **Impact**: None. Memory safety verified.
- **Recommendation**: None.
- **Status**: OK

### [Informational] TU-I3: Signature table read and DMA offset arithmetic are within bounds

- **File**: `tensor_unlock.c:88-108`, `tensor_unlock.c:137-165`
- **Description**: boot_image_ready (lines 77-84) validates the exact geometry expected: fw.size == 61304, image.size >= 60416, code_off == 256, code_sz == 35072, data_off == 35328, data_sz == 25088. With these invariants:
  - Signature table access: STOCK_SIG_TABLE_OFFSET(60) + idx(max 1) * STOCK_SIG_BYTES(384) = 444, end = 828. Well within fw.size(61304).
  - Signature write: STOCK_SIG_OFFSET(35344) + STOCK_SIG_BYTES(384) = 35728. Well within image.size(>= 60416).
  - IMEM DMA: code_off(256) + code_sz(35072) = 35328 = data_off. The DMA loop copies code_sz bytes from the image starting at code_off.
  - DMEM DMA: data_off(35328) + data_sz(25088) = 60416 = image.size minimum. The DMA loop copies data_sz bytes from the image starting at data_off.
  - DMA base address: `img_mem->paddr >> 8` fits in 41 bits (paddr is from physical memory allocation, well below 2^44 per TINYNV_MM_SIZE_MAX). The `>> 32` shift of that value is at most 9 bits, correctly masked with `& 0x1ff`.
  - For DMEM: `img_mem->paddr + data_off` cannot overflow since paddr < 2^44 and data_off = 35328.
- **Impact**: None. Arithmetic safety verified.
- **Recommendation**: None.
- **Status**: OK

## Error Path Analysis

### All error paths return nonzero -- VERIFIED

Every error path in tensor_unlock.c returns either `-1` directly or the result of `tinynv_fail(...)` which always returns `-1` (confirmed in `err.c:42`). The `goto fail_img` target at line 217 returns `-1`.

### boot_mem cleanup on error paths -- VERIFIED

The allocation sequence in tinynv_tensor_unlock (lines 278-312):
1. `malloc(V67_SIZE)` for v67 buffer -> freed at line 285 (error) or 288 (success). All paths covered.
2. `tinynv_alloc_boot_mem` for v67_mem -> on failure, tinynv_tensor_cleanup called at line 284.
3. `free(v67)` at line 285 (error path, before cleanup returns) or 288 (success path). All paths covered.
4. `tinynv_alloc_boot_mem` for meta_mem -> on failure, tinynv_tensor_cleanup called at line 303.
5. nv_dead checks at lines 289 and 306 call tinynv_tensor_cleanup before returning.

After fire_v67 (line 308): if `!g->tensor.pending`, cleanup is called at line 310. If pending is set (by fire_v67 at line 119), cleanup is deferred to the retry loop in gpu.c.

### Partial failure rollback -- VERIFIED WITH CAVEAT

If selectors are written but PLM restore fails (lines 326-342): the code attempts to roll back the selectors to their original values (lines 335-337). If the rollback itself fails (FEAT block unreadable), the error message reports "rollback unverified". The function returns -1 in all cases. The `g->tensor.pending` flag is not set in the selector-write path (it was set in fire_v67), so cleanup of DMA buffers depends on whether fire_v67 was called. This is correct: the DMA buffers are only relevant to the exploit fire, not to the selector writes.

### g->tensor.pending management -- VERIFIED WITH FINDING TU-M2

`pending` is set at line 119 (inside fire_v67, before the exploit fires) and cleared by tinynv_tensor_cleanup. The cleanup is called on:
- Error paths within tensor_unlock that happen after allocation but before fire_v67 (lines 284, 289, 294, 298, 303, 306).
- After fire_v67 returns, if pending is NOT set (line 310) -- this handles the case where fire_v67 itself cleaned up.
- By unmake_boot in gpu.c:51 during the retry loop.
- By gpu_close in gpu.c:156 during shutdown.

However, see TU-M2 for the stale verify_after_reset issue.

## tinynv_tensor_cleanup double-free safety -- VERIFIED

tinynv_free_boot_mem (mmu.c:308-313) calls `memset(m, 0, sizeof(*m))` and sets `m->paddr = TINYNV_BAD_ADDR` after freeing. This zeros `m->size`. tinynv_tensor_cleanup checks `m->size` before calling free_boot_mem (lines 351-352). Therefore, calling tinynv_tensor_cleanup twice is safe: the second call sees size == 0 and skips both frees.

## PLM open vs transport failure disambiguation -- VERIFIED

The design uses a "witness register" pattern: the PLM value 0xFFFFFFFF means "open" in hardware, but could also indicate a transport failure. The witness register (FEAT_SS0) is read alongside PLM. tinynv_tensor_poll_status checks `tinynv_feat_block_responds(witness)` first; if the witness is 0xFFFFFFFF (transport failure signature), the function returns FEAT_UNREADABLE rather than OPEN. This correctly distinguishes a true PLM-open (PLM=0xFFFFFFFF, witness=valid) from a wholesale transport failure (PLM=0xFFFFFFFF, witness=0xFFFFFFFF).

The residual risk (TU-H1) is a single-register corruption where PLM alone returns 0xFFFFFFFF but the witness is valid. Post-audit research (2026-11-25) clarified the mechanism: random bit-flips are effectively ruled out by PCIe LCRC (mandatory on every TLP) and optional ECRC. The real vector is a **PCIe completion timeout (CTO)**: if the GPU fails to answer a read in time, the root complex synthesizes 0xFFFFFFFF as a successful bus transaction — the error is only visible in AER sideband status bits that the driver must explicitly poll. Thunderbolt tunnels PCIe TLPs verbatim and adds no extra integrity layer, so the same CTO risk applies over the Razer Core X V2. The TU-H1 fix (PLM confirmation re-read) directly mitigates this: a CTO on the first read is extremely unlikely to repeat on the immediate second read of the same register. Sources: PCIe spec LCRC/ECRC, AMD QDMA completion-timeout documentation, Linux pci_ops.read() CTO behavior, Apple developer forum AER-on-TB confirmation.

## GA106 sticky PLM exception -- ASSESSED

tensor_unlock_state.h:39 accepts the transition 0xffffff8f -> 0xffffffef on PLM restore. This is documented as a GA106 hardware quirk where writing 0xffffff8f to the PLM register reads back as 0xffffffef (bit 6 is sticky-set on GA106). The exception is specific: only this exact before/after pair is accepted. It cannot mask a transport failure because:
- 0xffffff8f is not 0xFFFFFFFF (transport failure) or TINYNV_FEAT_BADF (device error).
- 0xffffffef is not 0xFFFFFFFF or TINYNV_FEAT_BADF either.
- Both are plausible closed-gate PLM values (most bits set, a few control bits differ).

The test at test_tensor_unlock_state.c:41 verifies that 0xffffff8f -> TINYNV_FEAT_BADF is rejected, confirming the exception is narrowly scoped.

Post-audit research (2026-11-25): the sticky-bit quirk has been observed **only on GA106** (RTX 3060). No upstream project (nv-uefi-unlocker, cmpunlocker, vgpu_unlock) documents per-SKU PLM readback behavior or performs restore verification at all — the macuda codebase comment is the sole source. GA107 is absent from all compatibility tables; GA102 and GA104 compatibility reports exist but do not log PLM readback after restore. The FEAT registers at 0x00823800 are entirely undocumented by NVIDIA. The hardcoded exception is the right shape: accept a known-safe mismatch, reject everything else. The behavior may be fuse- or stepping-dependent rather than die-dependent. Recommendations: (1) keep the exception GA106-only until tested on other SKUs; (2) the existing stderr log of before/after PLM values accumulates field data; (3) if the driver is tested on GA102/GA104/GA107, record whether bit-6 retention appears and update the exception; (4) consider a device-ID-indexed exception table if more SKUs exhibit different sticky behavior.

## Test Coverage Assessment

### What the existing tests cover

The 26 CHECK assertions in test_tensor_unlock_state.c provide good coverage of the pure-function state machine:

- `tinynv_feat_block_responds`: 4 tests covering valid witness, unlocked witness, all-ones rejection, BADF rejection.
- `tinynv_tensor_poll_status`: 7 tests covering normal polling, open detection, BADF PLM, unreadable witness, halted booter, timeout, and the critical "unreadable MMIO at deadline" case.
- `tinynv_tensor_selectors_match`: 6 tests covering unlock match, disabled match, SS1 mismatch, SS0 mismatch, unreadable readout, BADF readout.
- `tinynv_tensor_plm_restore_matches`: 5 tests covering exact match, GA106 sticky, unexpected open, unexpected close, BADF readback.
- `tinynv_tensor_retry_after_reset`: 4 tests covering retry-within-limit, stop-at-limit, non-retryable, no-pending.

### What the existing tests miss

1. **tinynv_feat_block_responds with value 0**: Not tested. `tinynv_feat_block_responds(0)` should return true (0 is not UINT32_MAX or BADF). This is correct per the implementation but untested.

2. **tinynv_tensor_poll_status priority when both halted and timed_out are true**: Not tested. The current implementation checks halted before timed_out, so `poll_status(closed, valid, 1, 1)` returns HALTED. This priority is arguably correct (halted is more informative than timeout) but should be tested.

3. **tinynv_tensor_poll_status with UINT32_MAX PLM and valid witness when halted**: Not tested. The result should be OPEN (PLM check comes before halted check), which means a halted falcon with an open PLM is reported as OPEN. This is correct behavior (the exploit succeeded) but the prioritization should be documented and tested.

4. **tinynv_tensor_selectors_match with readout == 0**: The test at line 30 passes readout=0 and expects true. This is correct for the disabled-selectors case but the test comment says "disabled selectors/fused readout accepted" -- the readout value 0 means "no fused features visible", which may or may not be a valid state depending on the hardware. No test covers readout being a typical non-zero fused value alongside unlock selectors.

5. **tinynv_tensor_plm_restore_matches with both values 0xFFFFFFFF**: Not tested. The function returns `after == before || (before == 0xffffff8f && after == 0xffffffef)`. With both 0xFFFFFFFF: `after == before` is true, so it returns 1 (match). This means a transport-failure readback (PLM was 0xFFFFFFFF before, 0xFFFFFFFF after) is accepted as valid. In context this is correct (PLM was already open and stayed open), but the test should explicitly document this case.

6. **No integration tests**: There are no tests that exercise the actual register read/write sequences, the DMA transfer logic, or the error paths in tensor_unlock.c itself. The state machine tests only cover the pure decision functions.

7. **No tests for build_v67**: The patch application logic has no tests. A test should verify that after build_v67, specific offsets contain expected values and all other offsets contain the fill value 0x0000019C.

## Recommendations

Ordered by priority (considering both severity and implementation cost):

1. **(High, low cost)** TU-H1: Add a PLM confirmation re-read in the poll loop after detecting OPEN.

2. **(High, low cost)** TU-H2: Add an `nv_dead()` check after the DMEM DMA wait and before the falcon parameter writes.

3. **(Medium, low cost)** TU-M2: Clear all tensor state fields in `tinynv_tensor_cleanup`, not just `pending` and `retry`.

4. **(Medium, low cost)** TU-M3: Cache the getenv result at the top of `tinynv_tensor_unlock` instead of calling getenv twice.

5. **(Medium, low cost)** TU-M1: Re-read PLM before restoring it to detect hardware auto-close.

6. **(Test gap)** Add `tinynv_tensor_poll_status` tests for the halted+timed_out priority and the OPEN+halted priority.

7. **(Test gap)** Add a `tinynv_tensor_plm_restore_matches(0xFFFFFFFF, 0xFFFFFFFF)` test to document the "already open stays open" case.

8. **(Test gap)** Add a `tinynv_feat_block_responds(0)` test.

9. **(Test gap)** Add a `build_v67` unit test verifying patch application and fill values.

## Card run 2026-12-01 (branch card/tensor-unlock)

First iCuda run of this module on the card. Binary `icuda 805623b40173` (the branch HEAD), RTX 3060 (GA106) through
a Thunderbolt eGPU, enclosure power-cycled just before the run so the card started stock. Workload: macuda's
`tensor_unlock_bench.c`, unmodified, FP16 GEMM, 3 warmup and 7 timed batches of 5. Logs are local, not in the
repository: `~/icuda-card-logs/icuda-tensor/20261201-235324/`.

- **All 14 steps valid** (B1-B6 stock, U1-U6 unlocked, L1 relock, L2 unset): rc 0, CHECK `mismatches=0 max_abs_err=0`,
  0 kernel DART / apciec / Read Response lines, service pids, server and dext unchanged, preflight OK before and
  after every step.
- **Medians (TFLOP/s) and ratios:** stock 13.97 / 20.78 / 21.26 at n=2048 / 4096 / 8192; unlocked 15.23 / 30.31 /
  30.83; ratio 1.090x / 1.459x / 1.450x (macuda 2026-11-18: 1.105x / 1.453x / 1.442x). The pre-set threshold for
  "reproduced" was at least 1.30x at 4096 and 8192: reproduced.
- **U1 (first unlocked run) fired once:** initial `PLM=0xffffff8f SS0=0x71000104 SS1=0x5`; PLM opened after 0.228 s;
  wrote `SS0=0x88888888 SS1=0x8`, readout 0; cold reset 0.41 s; boot 2 read `PLM=0xffffffef` (the GA106 pair
  assessed above) and "already present"; firmware up on boot attempt 2. U2-U6: 0 fires, "already present".
- **L1 (`TINYNV_TENSOR_UNLOCK=0`) fired once:** PLM opened after 0.229 s; wrote `SS0=0 SS1=0`, readout `0x400080`;
  cold reset 0.41 s; boot 2 "selector override enable bits already clear". L1 4096 median 20.79. L2 (variable unset)
  20.76, stock speed. The card was left at `SS0=0 SS1=0`, not its original cold values; only an enclosure power
  cycle restores those.
- **TU-M2 revert confirmed.** The revert (805623b) was exercised: boot 2 of U1 and of L1 ran the post-reset selector
  check, read the selectors and verified them. The other branch fix (3c0a56b, contiguous V67 range) ran before both fires
  and did not refuse; the segment count of the 64000-byte mapping is not logged.

Open items:

1. Closed as not a discrepancy of this run: the stock `SS0` read here, `0x71000104`. macuda's own 2026-11-18 logs show
   both values before firing, on a card that opened cold: `SS0=0x51000104` (`logs/shim-bench-20261118-191805.log`,
   `logs/shim-probe-20261118-212503.log`, `logs/shim-probe-20261118-213106.log`) and `SS0=0x71000104`
   (`logs/archive-worktrees/macuda-tensor-unlock/shim-bench-20261118-193458.log`). Bit 29 varies in the stock state; why
   it varies is unknown.
2. Closed: icudad's joblog ends every RESET it takes up (a whole request that passed its checks) with exactly one line,
   for a client's RESET and for the cold helper's alike. A RESET refused before forwarding gets no RESET line: one in
   `--readonly` mode, one that fails `tg_req_check`, one sent by a client that icudad refuses (WEDGED, queued, or
   while the cold helper runs), and one the client cut mid-message. The four forms, where WHO is
   `client N: client-issued RESET` for client N and `cold helper: RESET` in the cold helper's session:
   - `icudad: WHO -> ok (status 0) after X ms`, or `icudad: WHO -> error (status S) after X ms`: the server's reply was
     written to the requester's socket.
   - `icudad: WHO -> ok (status 0), not delivered (REASON) after X ms`, or
     `icudad: WHO -> error (status S), not delivered (REASON) after X ms`: icudad took the server's reply, and writing
     it to the requester failed.
   - `icudad: WHO not delivered (REASON) after X ms`: the request went to the server (a request cut mid-send counts:
     the drain after the session finishes sending it), and the session ended before its reply was written to the
     requester. This does not mean no reply was read: a burst reads several replies at once and can stop before
     passing this one on, and a reply out of step with icudad's queue is read and dropped.
   - `icudad: WHO never sent to the server (REASON) after X ms`: no byte of the request went to the server. The session
     ended while the request waited in icudad's unsent batch, in a batch whose send failed before reaching it,
     or before it joined a batch (waiting for room in icudad's queue, or the batch ahead of it failing).

   For example, the cold helper's reset with resident firmware logs `icudad: cold helper: RESET -> ok (status 0) after X
   ms`. REASON is one of:
   - `client gone`: the requester closed, a write to it failed, it took no reply for `ICUDAD_CLIENT_MS`, or polling
     its socket failed. In the cold helper's session the requester is the helper.
   - `icudad stopping`: icudad was asked to exit (a signal, or its supervisor exiting). A cold helper's session is not
     stopped this way, so its lines never carry this reason.
   - `server failed`: the upstream call failed, broke contract, or the server ended the stream.
   - `icudad internal error`: icudad's own failure (out of memory, the engine refusing a batch, kevent failing, or a reply
     out of step with icudad's queue).

   REASON names why the session stopped passing replies on, so RESETs queued behind the first failure carry the same
   reason. When causes coincide, the line names one of them, not necessarily the first: a write to the requester that
   is waiting for room reports `icudad stopping` once an exit has been asked for, even if the server or the requester
   failed at the same time. Otherwise it is the cause that ended the reply side; when the reading side ended first, that
   is the reading side's cause. X runs from icudad taking the request up (the start of its dispatch), for every
   form. owntest's `reset_joblog*` cases pin each of the four forms, the cold helper's attribution, and the reasons
   `client gone`, `icudad stopping` and `server failed`; `never sent to the server` is pinned both for a request
   waiting for room (`reset_joblog_unsent`) and for one in a batch whose send failed before any byte left
   (`reset_joblog_unsent_batch`). Three paths have no test because no fake reaches them reliably:
   - `icudad internal error`: the engine checks every reply against its own record of the request (`common/tg.h`
     `tg_resp_check`), so the out-of-step check cannot fire from the server. The other causes need an allocation failure,
     a kernel failure, or an engine refusal that icudad's own limits rule out.
   - `never sent to the server` after a batch cut mid-send: a batch is at most 2 KB, and the socket would have to
     break partway through writing it.
   - `never sent to the server` for a request still in a batch icudad never tried to send. The session must end
     after the RESET joins the batch and before the end of that client read flushes it: an exit request arriving
     between two messages, or a later message of the same read finding the reply side already ended (client gone,
     server failed or internal error; `room()` returns without flushing), or a failure growing the read buffer.

   The 2026-12-01 run predates these lines, so its reset evidence is in the client's stderr only.
3. The human review in item 3 of `docs/import-plan.md` is still open.
