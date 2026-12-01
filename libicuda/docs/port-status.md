# libicuda driver port: status (phase 1b skeleton)

Update 2026-11-25: an agent-written source review of the optional tensor unlock module exists
(`docs/audit/tensor-unlock-audit.md`, 2026-11-25: 2 high and 3 medium findings, all marked fixed). The human review
that item 3 of docs/import-plan.md's pre-release list requires ("reviewed by a human or rewritten") has not been done.
A live icuda card run with `TENSOR_UNLOCK=1` passed on 2026-12-01 (docs/audit/tensor-unlock-audit.md). The last sentence of the next paragraph is kept as
written.

Update 2026-11-23: The GA10x tensor unlock path is available as an optional `TENSOR_UNLOCK=1` build. The fp8 cut
described below remains the default build. The optional module is GPL-2.0-only (see `NOTICE`), and its SEC2 buffers
are freed only after cold reset or confirmed bus-master quiesce. Its offline state and transport checks pass; a live
icuda card run and an independent source review remain outstanding.
The failed-boot retry now keeps bus mastering verified off through tensor, GSP and falcon DMA cleanup, then
re-enables it with PCI_COMMAND readback before the next attempt (the `unmake_boot` part of D-H4).

The driver is macuda 4dfe821 `cuda-shim/libtinynv`, moved onto libicuda's transport (`libicuda/include/icuda_pci.h`,
`libicuda/docs/transport.md`). This step is the skeleton: every file named below compiles under
`-Wall -Wextra -Werror` into `build/libicuda.a`, its call sites use the transport's contract, and **no audit finding is
fixed**. The module agents fix them, one module each, in parallel.

Every ported file starts with its origin (macuda path, commit 4dfe821) and its audit section. A line the port had to
touch anyway that carries a finding says so: `// AUDIT <module>-<id>: left for module work`. Line numbers in markers and
in the audits are macuda's.

## Layout

| Directory | Module | Makefile variable |
|---|---|---|
| `libicuda/src/bringup/` | C: bring-up (dev, vbios, flcn, gsp, fw, mmu, pt, image, sha256) | `DRV_C` |
| `libicuda/src/exec/` | D: execution (exec, submit, qmd, arena, tlsf, cubin, gpu) | `DRV_D` |
| `libicuda/src/drv/` | glue: the API (tinynv.c), errors, build id, the loss latch's driver half, shared headers | `DRV_G` |
| `libicuda/include/tinynv.h` | the driver's public API | (header) |
| `libicuda/test/drv/` | driver tests, `run.sh`, `analyze.sh`, the analyzer baselines | `DRV_T`, `DRV_TESTS` |

The transport (`libicuda/src/*.c`) is unchanged and sits outside these directories, so `xporttest`, `replaytest`,
`red_prev.sh` and the tsan globs see none of the driver. `image.c` is in C, as the import-plan table places it, though
D-H1 and C-H3 both name it. `exec.c` is not split. Module D owns that split.

## Per file

Verdicts come from the audit headers. "Port" is what this step did. Markers are the `AUDIT` lines in the file.

| File | Origin (macuda 4dfe821) | Audit verdict | Port | Open AUDIT markers | Tests |
|---|---|---|---|---|---|
| bringup/dev.c, dev.h | src/dev.c, .h | C: keep, fix H2 M2 M7 L4-L6 | config ops return status and are checked; cfg_write_flush checks write and read-back; reset/GFW/`tinynv_wait_reg` polls stop on `icd_state`; `icd_reset`, `icd_bar_open/close`; `tinynv_dev_quiesce` returns `icd_quiesce` | C-M7 ×2, C-L4 ×3, C-L6 ×2, C-H2 ×2, C-L5 | test_open_null (pass); test_dev (skip: no trace) |
| bringup/vbios.c, .h, vbios_structs.h, fwsec_signature.h | src/vbios.c, … | C: keep, fix L1 M5 | headers and includes only | none | test_fwsec_signature (pass) |
| bringup/flcn.c, .h | src/flcn.c, .h | C: keep, fix M5 M7 L2 L3 L16 | FSP queue poll stops on `icd_state`; tensor unlock cut (below) | none | test_dev (skip) |
| bringup/gsp.c, .h | src/gsp.c, .h | C: rewrite queue layer H1 M6 L7; fix H4 M9 L8 L9 | rpcq_attach and unload polls stop on `icd_state`; `cfg_peek` for config reads in diagnostics; system-info config reads checked; `->lost` → `tinynv_gpu_lost` | C-H1 | test_dev (skip) |
| bringup/fw.c, fw.h, fw_layout.h | src/fw.c, … | C: fix M8 L14 | includes `../exe_path.h` | none | test_fw (hash half pass; firmware half skip) |
| bringup/mmu.c, .h | src/mmu.c, .h | C: keep, fix M1 M2 M4 L10 | `icd_dma_alloc/free`; VRAM sub-window through `icd_bar_sub`; `tinynv_bar_info` | C-M4 | test_mm ×3 (pass), test_open_null |
| bringup/pt.c | src/pt.c | C: keep, fix M1 M3 L11 L12; H4 | `icd_dma_alloc/free`, `tinynv_bar_info`; `zero` arg unused (`(void)`) | C-M4 (zero not honoured), C-L11/D-L16 | test_mm ×3 (pass) |
| bringup/image.c, cubin.h | src/image.c, cubin.h | C-H3, D-H1: fix / rewrite with cubin.c | headers only | none | test_image (skip: no norm.cubin), test_reloc (pass) |
| bringup/sha256.c, .h | src/sha256.c, .h | C: keep | headers only | none | test_fw hash vectors (pass) |
| exec/exec.c, exec.h | src/exec.c, .h | D: rewrite error and lifetime paths, split; H3 H5-H9 M3 M4 M6 L8 L11 L12 L14 L15 L18 | renames only (view types are `icd_bar_t`) | none | test_exec_mode, test_delta, test_arena, test_api ×2, test_events, test_upload_order, test_ce_route, test_kernel_attrs, test_module_unload, … (pass) |
| exec/submit.c, .h | src/submit.c, .h | D: fix H3 M5 L9 L10 | GP_PUT read-back is a split read with a token (`icd_rd_issue` in ring_send, `icd_rd_take` in ring_complete); `transport_dead` → `icd_state` | D-H3 ×2, D-M5 | test_submit (pass) |
| exec/qmd.c, .h | src/qmd.c, .h | D: keep; L11 | headers only | none | test_qmd, test_qmd_hw ×2, test_qmd_cost (pass) |
| exec/arena.c | src/arena.c | D: keep, fix L7 | headers only | none | test_arena (pass) |
| exec/tlsf.c, .h | src/tlsf.c, .h | D: keep, fix M1 L1 L6 | headers only | none | test_tlsf_used, test_mm (pass) |
| exec/cubin.c | src/cubin.c | D: rewrite; H2 M4 L1-L5 L17 | headers only | none | test_cubin ×4, test_elf_abi, test_num_barriers (pass); test_global, test_thread_limit (skip: NVIDIA images) |
| exec/gpu.c, gpu.h | src/gpu.c, .h | D: fix H4; L13 | loss latch is `icd_lost_t`; GSP/falcon teardown runs only when `icd_quiesce` reads OFF (UNKNOWN means nothing is freed); tensor cleanup/retry cut; rescue removed; ring token fields | D-H4 | test_open_null (pass) |
| drv/tinynv.c | src/tinynv.c | A-B: teardown rewrite (C1 H3 H5 M6 L3); D H9 M1 M2 M6; C H2 L11 for the API | teardown is `put_the_card_down`, registered with `icd_atexit_teardown` (opener only); signal handling is `icd_crash_install` (it returned a count the port compared with ICD_OK, refusing every boot; on feat/first-model it returns ICD_OK only when every required signal is covered, and the boot refuses otherwise: `test_shim_api boot_gate`, `test_crash_gate`); `quiesce_and_continue`, `catch_the_ways_out`, rescue and sysfs deleted; device from `icd_open_tinygpu` | D-H4, C-H2 | test_events, test_witness (pass) |
| drv/gpu_lost.c | src/lost.c (driver half) | A-B: keep, fix M1 L3 L4 | onto `icd_lost_*` (libicuda/src/lost.c); rescue deleted | none | test_open_null (pass) |
| drv/err.c | src/err.c | A-B read it (H3), no verdict | adds `tinynv_fail_xport` (status + `icd_state` reason) | none | (through every test) |
| drv/build_id.c, tinynv_internal.h, nv_regs.h, nv_structs.h, arch_compat.h | src/… | **none: no audit read these** | include renames; `tinynv_internal.h` (was `internal.h`) gains `tinynv_cfg_peek`, `tinynv_bar_info` | none | test_arch_compat (pass) |
| drv/nv_io.h, tensor_cut.h | new | n/a | `nv_rd32`/`nv_wr32`/`nv_rd_block`/`nv_wr_block` check every status and route a failure through `tinynv_io_fail` (below); `nv_live`, `nv_dead`; the fp8 cut | none | test_xport_fail, test_open_null |
| include/tinynv.h | cuda-shim/include/tinynv.h | E-F: keep | as is | none | test_api, test_fw |

The unreviewed files (`build_id.c`, `tinynv_internal.h`, `nv_regs.h`, `nv_structs.h`, `arch_compat.h`) break the
owner's rule as it stands. They are imported because nothing compiles without them. They need a reviewer before
phase 1b closes.

## Transport failures in the driver

transport.md's "keep the void style; the latch is the contract" assumed every failed access latches. It does not: by
the transport's contract a `ICD_REFUSED` (TinyGPU's status 1) or `ICD_EFULL` leaves the session intact, so a refused
doorbell or register write was silent and `nv_dead` stayed 0. The port now closes that in the driver, not the
transport:

- **One path.** Every MMIO wrapper (`nv_io.h`), the split read's issue and take (submit.c) send any non-OK status to
  `tinynv_io_fail` (err.c). If the session is not latched yet it latches it `ICD_ST_LOST` ("the driver's register write
  of 4 bytes at bar 0 + 0x... was refused by the device side"), so `nv_dead` is true and every poll, wait and doorbell
  after it stops. The access that ended the session is written to `tinynv_last_error`; later failures are not (they
  would overwrite the cause). `tinynv_gpu_lost_fail` carries the session's reason too.
- **Transport unchanged.** Latching REFUSED/EFULL on MMIO inside the transport was considered and not done: the status
  means "intact" for config ops too, where the driver checks and decides (a refused config read during a reset poll is a
  failed reset; a refused restore is a failed restore), and xporttest pins that contract. Whether a refused register
  access is fatal is the driver's policy, so the driver latches. No file under `libicuda/src/*.c` changed.
- **Propagated.** `tinynv_dev_restore_decode` returns -1 on a config access that failed or a restore that did not
  take (was: 1, "restored"); gsp.c's two callers propagate it. The reset polls (dev.c, open and `reset_cold`) end on the
  first refused config read. The MMU invalidate wait (pt.c) and the chain-of-trust unload's halt wait (gpu.c, where
  all ones read as "halted") stop on `icd_state`. The exit teardown and crash handler are registered before the open,
  and the open fails if either cannot be.
- **fp8.** In the default build (`TENSOR_UNLOCK=0`; see "Cut and deleted" for the opt-in build), `TINYNV_TENSOR_UNLOCK` set to anything but empty or `0` fails `tinynv_gpu_open` (and `device_boot`) before any
  device op. The old check sat after FWSEC (WPR2 already up) and the chain-of-trust boot never reached it.

`test_xport_fail` checks each of these on the null device with a wrapper that refuses chosen accesses, and the fp8 cut
on a mock that counts every device op (0 with the knob on; more than 0 with it `0` or empty, the control). Each check
was shown to bite by reverting its fix on its own: fp8 at open, the io latch, the doorbell check, the restore's -1 and
the `reset_cold` poll each turn the test red.

## AUDIT markers

16 in module C, 7 in module D (`grep -rn "AUDIT [A-F]-" libicuda/src`):
C-H1 (gsp.c), C-H2 ×3 (dev.c ×2, tinynv.c), C-M4 ×2 (mmu.c, pt.c), C-M7 ×2, C-L4 ×3, C-L5, C-L6 ×2 (dev.c),
C-L11/D-L16 (pt.c), **C-L17** (mmu.c: new, not in the audit; macuda mmu.c:250 passes `&base` in `bar_info`'s size slot,
so in faithful mode every page address after the first is wrong); D-H3 ×2, D-M5 (submit.c), D-H4 ×3 (gpu.c ×2:
`unmake_boot` frees right after `reset_cold` turns MASTER back on, and `gpu_close`; tinynv.c: `exec_fini` frees DMA
before the quiesce, even after a failed drain), D-M6 (tinynv.c `booted()`: `g_lock` held across the boot and every
wait).

## Cut and deleted

- **fp8 / tensor unlock: updated 2026-11-25.** The module is now imported as an opt-in build
  (`libicuda/src/bringup/tensor_unlock.c`, `tensor_unlock.h`, `tensor_unlock_state.h`).
  - Default build, `TENSOR_UNLOCK=0` (`Makefile:24`): `tensor_unlock.c` is filtered out of the library
    (`Makefile:33`) and the cut below still holds. `src/drv/tensor_cut.h` holds only the refusal check
    (`tinynv_tensor_unlock_cut`): `TINYNV_TENSOR_UNLOCK` unset, empty or `0` boots as before, any other value fails
    the open before any device op.
  - `TENSOR_UNLOCK=1` (`Makefile:28-31`): the module is compiled with `-DICUDA_TENSOR_UNLOCK` and
    `test_tensor_unlock_state` is added to the driver tests. The cut sites are restored under
    `#ifdef ICUDA_TENSOR_UNLOCK` (flcn.c, gpu.c, gpu.h, tinynv.c). `TINYNV_TENSOR_UNLOCK` then accepts only unset,
    empty, `0` or `1` (`tinynv_tensor_option_check`); the unlock runs on Ampere (architecture 0x17) only.
  - Original text (phase 1b skeleton): (macuda `tensor_unlock.c`, `.h`, `tensor_unlock_state.h`): not imported. The cut sites are
  listed in `src/drv/tensor_cut.h`: flcn.c:396 (call removed), gpu.c:46/:163 (cleanup), gpu.c:74-87 (retry), gpu.h:26-31
  (state). With `TINYNV_TENSOR_UNLOCK` unset, empty or `0` the boot is what macuda's was with it off. Any other value
  fails the open before any device op and says the path is not in libicuda (test_xport_fail, test_open_null).
- **Rescue, watchdog, emergency clear** (`tinynv_gpu_rescue`, the SIGTERM/atexit quiesce chain, `tinynv_bmclear`):
  deleted. Under the accepted design the handler only marks and `_exit`s, icudad clears bus mastering, and teardown
  runs only in the opener through `icd_atexit_teardown`.
- **Not ported (src):** `pci_sysfs.c` (Linux only); `pci_tinygpu.c`, `pci_replay.c` (replaced by phase 1a);
  `tools/tinynv_bmclear.c`; `tinynv_smi`; `tinynv_rpc_stats_boot_done` (stats hook only).
- **Not ported (tests):** test_pci, test_tg_dead, test_tg_sigpipe, test_bmclear, test_watchdog, test_paths (.c/.sh),
  test_teardown_term/skip/lost, test_lost (rescue and TinyGPU-specific; `icd_lost` is covered by xporttest), test_hw_*
  (need the card), test_tensor_unlock_state, test_server_script.sh, test_headers (needs the NVIDIA source tree).
  Update 2026-11-25: test_tensor_unlock_state has since been ported; it runs only in the `TENSOR_UNLOCK=1` build.

## Tests

`make test` and `make test-asan` run `libicuda/test/drv/run.sh` (plain build, then ASan/UBSan). Each run is `pass`,
`xfail <audit id>` (must fail, counted apart, and an unexpected pass fails the run), or a named skip for an input that
is not in this tree. Currently: **29 test programs built; 25 of them run, in 32 runs: 32 passed, 0 expected-fail, 0 failed, under both builds (ASan/UBSan with -fno-sanitize-recover; no sanitizer output in build-asan/drv-logs). 5 skipped:** test_global,
test_thread_limit (`ICUDA_NV_FIXTURES`), test_fw firmware half (`ICUDA_FW_DIR`), test_image (`ICUDA_NORM_CUBIN`),
test_dev (`ICUDA_TRACE`).

No test needed a module fix to pass, so nothing is marked expected-fail. That does not mean the findings are absent. It
means no offline test reaches them.

**Uncovered.** The replay trace for the boot is not in this tree, so test_dev skips. The recorder that makes one now
exists (`src/pci_record.c`, `ICUDA_RECORD`; the card run is `kill-client.sh --record-boot`, docs/boot-trace.zh-TW.md),
and its round trip runs offline on mock_tg (`make test-record`): test_dev replays a recorded open there with 0
divergences. The card's trace was recorded on 2026-11-21 (kept under ~/icuda-card-logs/icuda-trace/, never committed): with ICUDA_TRACE set,
test_dev replays it from the first register read through `tinynv_gsp_init_queues` with 0 divergences (42995 of 70882
operations; the rest is exec, sensors and the exit teardown, which test_dev does not drive), after the start-up wait's
wall-clock PCI_COMMAND check was declared timed (`icd_cfg_rd_timed`, docs/boot-trace.zh-TW.md). Without ICUDA_TRACE,
what follows still holds. The adapted sites in flcn.c and
gsp.c, and the post-open parts of dev.c, are compiled and analysed but **not executed** by any test here.
test_dev itself was ported onto the replay API but has **never been executed**: no `.trace` exists under macuda or icuda, and recording one needs the card. `test_open_null` (new, written for the port) runs only the open on the null device: identity, reset, bus mastering,
BAR1, MM init, close with quiesce. It also checks a poll ending at once on a latched session, the loss mapping and the
fp8 cut. Module C's first job should be a recorded trace, so test_dev runs.

Test-side port changes: test_dev runs on `icd_open_replay` and `icd_replay_*`. test_mm's stub backend is a mock
`icd_dev_t` and `icd_bar_ops`. test_upload_order and test_ce_route build host views on the null device (`host_view`).

**Spike cubins** (`test/drv/fixtures/spike/`) are not tracked in macuda. They are its build output of `spike/vecadd.cu`
and `printf_kernel.cu`, copied as built. sha256: printf_kernel.sm120 `e0cca347…96c8`, vecadd.sm120 `b394c60e…e9d3`,
vecadd.sm86 `bb746d31…af0fec`, vecadd.sm90 `dfc7d69f…4603` (prefixes. `shasum -a 256` gives the full values).

## Static analyzer

`make analyze` keeps its zero-finding rule for `common/`, `icudad/` and `libicuda/src/*.c`. The driver has 19 findings
that the same analyzer reports on macuda's own files, with the same messages. No audit ran the analyzer. They are
listed, untriaged, as C-SA1..7 and D-SA1..5 in `libicuda/test/drv/analyze-baseline-{C,D}.txt`, each keyed by file,
enclosing function, checker and message. `analyze.sh` fails on any clang error or non-zero exit, on a finding not
listed, and on a listed one that has gone. Controls: a file that does not compile fails the check; the same message
attributed to a different function (one fixed, the same added elsewhere) fails it as one new and one gone. A module fixes a
finding and deletes its line in the same commit. D-SA5 (tlsf.c shift) is the expression D-M1 names.

## Compiler warnings

macuda built with `-Wno-unused-parameter`. Under `-Wextra -Werror` three warnings showed. Two were harmless, given a
`(void)` cast: `tinynv_host_free`'s `d` and `tinynv_va_ledger_free`'s `size`. The third is a real finding: pt.c's `zero`
argument is ignored. It got a `(void)` cast with an `AUDIT C-M4` marker. There are no per-file suppressions.

## What module agents need first

1. **Locks across waits (D-M6).** macuda holds `g_lock` across card waits. The transport serialises its own ops, and
   the driver must not hold its own lock while waiting on the card. This is not fixed. It is the first structural
   change for D and for the glue.
2. **Your own Makefile block.** C edits only `DRV_C` and its tests, D only `DRV_D`. `DRV_TESTS` and `run.sh` lines are
   grouped per module. Keep them that way to avoid merge collisions.
3. **Names.** The `tinynv_*` names are kept. Renaming them is a separate change, not part of a fix.
4. **Two error slots.** `tinynv_last_error()` is the driver's and `icd_last_error()` is the transport's. Use
   `tinynv_fail_xport(d, rc, what)` to carry a transport status into the driver's slot with `icd_state`'s reason.
5. **Replay is op for op.** The boot path's transport ops were not added, removed or reordered. Any change that does so
   needs a new trace.
6. **The cut.** fp8 stays out until tensor_unlock.c is reviewed. `tensor_cut.h` lists every site that needs restoring.

## Open after the second verification (2026-11-20), for module work

The port is merged with these left to modules C and D (they do not weaken the transport contract: the session is latched LOST, so later device ops fail, but the driver's error text or return value can be wrong):

- Per-thread error slot: the first cause can be overwritten in a thread race (nv_io.h:22 / err.c:55), in a forked child, and by follow-on messages ("reads all ones: fallen off the bus" at dev.c:336, :417, tinynv.c:488 hides a refused read). Module D (with D-M6). Done in module D (feat/module-d): the session's first cause is pinned per pid and appended to later failures; test_err_slot.
- A refused read can return success: `tinynv_wait_reg` checks the value before `nv_dead` (dev.c:55-56; flcn.c:94, :124, gsp.c:103, :136; C-M7); `reset_cold`'s final WPR2 read takes all ones as success (dev.c:419-420, new: C-L18); `wait_gfw_ampere`'s scratch read (dev.c:78). Module C.
- Config statuses still turned into values: dev.c:138 (refused BAR read as cleared BAR), dev.c:266/269/271/390 (capability walk, link reads give 0), dev.c:369-378 (reason replaced), gsp.c:446 (refused peek skips the window-loss check), gpu.c:149 (unload status, D-H4). Module C/D. gpu.c:149 done in module D: the close reports a failed unload; test_gpu_close.
- Fixes covered only by reading, no failing test yet: pt.c:352 invalidate poll, gpu.c:133 unload poll, gsp.c:1850 restore propagation, tinynv.c:289 teardown registration. Module C/D add tests. Module D defers its two (feat/module-d). gpu.c:133 is reached only with nv_live, which needs a card, plus a
  chain-of-trust unload. tinynv.c:289 can fail offline only in a forked child (EFORK), where the open is refused at its
  first transport op whether or not the check is there, and reaching it needs a TinyGPU session (mock_tg plus icudad,
  modules A/B).
- `tinynv_device_cc` (tinynv.c:463) makes 2 BAR0 reads with the fp8 knob set (no device state change).

**2026-11-22 follow-up:** the CE lost-wait, failed-open sole-session count, stale abandoned-batch cause, and duplicate global-object name issues below are fixed and have offline regression coverage. The torn PTE item remains deferred as noted below.

### Module D, open after the third verification (2026-11-20; all six items confirmed)
- Low, copy.c:321/331: a gpu lost during the CE bring-up self-check wait falls back to the graphics queue and the exec open returns 0 on a lost gpu (contradicts the comment at copy.c:284). Safe today because raw_stage refuses on a lost gpu (submit.c:325); make the wait's health check poison.
- Low, err.c sole-session count: open paths that fail after icd_dev_init without icd_close (pci_tinygpu.c:308 and :313, pci_null.c:130) leave the count raised, so later lone sessions lose their cause for the life of the process (never a wrong cause). Call icd_close, or undo the count, on those paths.
- Card-only: a GP_PUT that already landed in USERD stays advanced after a failed submit; whether the engine fetches it without a doorbell needs the card.

### Module C (branch feat/module-c)

Every module C item above is done; the per-finding record, with each red-to-green test, is the "Status after the module
C work" section of docs/audit/C-bringup.md. In short: the refused-read items (wait_reg, wait_gfw_ampere, reset_cold's
WPR2, C-M7/L18) use `tinynv_rd32_chk`; the config statuses at dev.c:138, the capability walk and gsp.c's start-up wait
fail on a refused read (`tinynv_dev_link` stays report-only); pt.c:352 and gsp.c:1850 have tests (test_mm_bounds
invalidate_refused, test_gspq restore_fails). Every `AUDIT C-` marker is gone, the last (tinynv.c, C-H2) with the
call wired after module D merged (below).

For module D (outside module C's files, listed rather than edited):
- DONE after the merge (module C, with module D's agreement): `gpu.c`'s open calls `tinynv_dev_open_failed(&g->dev)`
  when `tinynv_mm_init` fails, and `tinynv_mm_init` gives back its allocators on failure; `tinynv.c`'s failed open
  calls it too, as a backstop (idempotent). The rule (C-H2): the driver never clears bus mastering; a failed open after
  it was asked for ends the session, and the owner (icudad) clears it on the disconnect. test_bringup_checks
  open_fails_in_mm_init (4 checks red before).
- `exec.c:804` prints `err_len`, which is now the payload length a consumer may read (gsp.h), not the record length.
- `tinynv.c:737` passes `n + slack` unchecked; the allocators now refuse anything past 2^44 (C-M1), so a wrapped sum is
  refused there, but the sum itself should be checked where it is made.
- L10: the boot retry in `gpu.c` should return boot images' video memory once no falcon holds it.
- DONE after the merge: image.c reads every section's bytes through the reader's `tinynv_cubin_bytes()` (one helper,
  `sec_bytes`, that also requires image.c's own `in_file()` bound and the same size; no raw `c->img + off` read is left)
  and lays out against `TINYNV_CUBIN_IMAGE_MAX` (256 MiB) in place of its own 1 GB bound. Every other bound in image.c
  stays: the accessor refuses only NOBITS and trusts the parse, and test_image_bounds and fuzz_image hand image.c section
  tables no parser checked. The 265-cubin corpus still loads every kernel (258 files, 10,498 kernels, 0 refused).
- DONE after the merge: `test/drv/fuzz_cubin.c`'s `image_would_leak()` skip and its `span = UINT64_MAX` line are gone
  (image.c frees on every refusal, C-L13; the empty-PROGBITS NULL + 0 at the old image.c:108 is fixed, test_image_bounds
  empty_first_progbits, clean under UBSan on the merged tree). fuzz_cubin's image stage now also checks image.c against
  the reader: the kernel's laid-out code is the descriptor's `.text` byte for byte, bank 0's size is the descriptor's
  `const0_size`, every bank, the text and every relocation lie inside the image, and the layout-only request agrees
  (a 16-byte text offset error is caught on the first seed). D's deterministic gate: 100k mutants, 23,726 images
  relocated. The 32 MiB image-stage bound is about legitimate NOBITS layouts under ASan and stays.

Test counts added by module C: test_gspq 77 checks (+ seq 16), test_image_bounds 24 cases (71 checks), test_parsers
12 checks, test_mm_bounds 20 cases, test_bringup_checks 14 cases; `make fuzz-c` runs 9 libFuzzer targets
(libicuda/test/fuzz), fuzz_image among them: image.c against a reference model of its refusal rules. After the second
fresh verifier (docs/audit/C-bringup.md, status rows "second verifier, 698cda9"), image.c refuses a duplicated kernel
text section, a doubly bound or malformed constant bank, partial and overlapping relocation records, and applies REL's
implicit addend; the page-table walk reports a lost session first at every level, and so does an unmap whose
invalidate fence reads all ones (test_mm_bounds h4_lost_sweep: 4 KB map, multi-run map and unmap, 1,068 cases). For module D: cubin.c's descriptor
takes the first `.text.<k>` and image.c now refuses two, so they cannot disagree on a load that succeeds; and
tlsf.c's `tinynv_tlsf_release` walks the whole block list per call (quadratic frees over many 4 KB blocks: the cause of
fuzz_pt's low throughput, worked around in the harness, not fixed in tlsf.c).

### Module C, open after the third verification (2026-11-20; items 1, 2, 4-7 confirmed, 3 confirmed for whole all-ones words)
- Low-medium, fail-closed but misreported (R1): icd_mapped_rd (icuda_pci.h:232-236) reads an 8-byte entry as two 32-bit loads, so a card lost between them gives low=real, high=0xffffffff; entry_read (pt.c:66) latches only on a whole all-ones word, and level_down refuses at the M3 check (pt.c:240) with "corrupted or foreign entry" while the session stays OK (220 of 1,944 torn cases). Latch LOST when either half reads all ones, or re-read the word. Separately, a one-time corruption of a single read (no lost card) can make an unmap clear a root entry and return success.
- Torn 8-byte PTE read: deferred: no offline reproduction (3 synthetic shapes passed unfixed).
- Low (R2, pre-existing): tinynv_cubin_global takes the first of two OBJECT symbols with the same name (image.c:557-583); refuse duplicates. None of the 245 real ELFs has one.
- R_CUDA 0x38/0x39 (ABS32_LO/HI): NVIDIA ABI numbering and on-card behavior lack primary confirmation; REL refuses them and no surveyed real cubin uses them (all 34,042 relocations are type 2).
- Offline source evidence: macuda's tinygrad-stable `33cd373ad35371ccb483c9645d0c0637a04debc2`, `tinygrad/runtime/ops_nv.py:275-280` writes type 0x38's low and 0x39's high address half as little-endian four-byte fields at offset +4. `test_image_bounds cuda_half_relocations` pins those bytes and guards. This independently corroborates the implementation, not NVIDIA's ABI documentation or hardware behavior; no real 0x38/0x39 fixture was found, so those remain unverified on the card.
- Image bytes differ from macuda's for 531 of 608 real images: REL implicit addends, all in .rel.debug_frame (constant-bank REL addends are all zero), so kernel code and banks are unchanged.
