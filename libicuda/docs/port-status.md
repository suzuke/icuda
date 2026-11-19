# libicuda driver port: status (phase 1b skeleton)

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
| drv/tinynv.c | src/tinynv.c | A-B: teardown rewrite (C1 H3 H5 M6 L3); D H9 M1 M2 M6; C H2 L11 for the API | teardown is `put_the_card_down`, registered with `icd_atexit_teardown` (opener only); signal handling is `icd_crash_install`; `quiesce_and_continue`, `catch_the_ways_out`, rescue and sysfs deleted; device from `icd_open_tinygpu` | D-H4, C-H2 | test_events, test_witness (pass) |
| drv/gpu_lost.c | src/lost.c (driver half) | A-B: keep, fix M1 L3 L4 | onto `icd_lost_*` (libicuda/src/lost.c); rescue deleted | none | test_open_null (pass) |
| drv/err.c | src/err.c | A-B read it (H3), no verdict | adds `tinynv_fail_xport` (status + `icd_state` reason) | none | (through every test) |
| drv/build_id.c, tinynv_internal.h, nv_regs.h, nv_structs.h, arch_compat.h | src/… | **none: no audit read these** | include renames; `tinynv_internal.h` (was `internal.h`) gains `tinynv_cfg_peek`, `tinynv_bar_info` | none | test_arch_compat (pass) |
| drv/nv_io.h, tensor_cut.h | new | n/a | `nv_rd32`/`nv_wr32` (all ones on failure), `nv_live`, `nv_dead`; the fp8 cut | none | test_open_null |
| include/tinynv.h | cuda-shim/include/tinynv.h | E-F: keep | as is | none | test_api, test_fw |

The unreviewed files (`build_id.c`, `tinynv_internal.h`, `nv_regs.h`, `nv_structs.h`, `arch_compat.h`) break the
owner's rule as it stands. They are imported because nothing compiles without them. They need a reviewer before
phase 1b closes.

## AUDIT markers

15 in module C, 5 in module D (`grep -rn "AUDIT [A-F]-" libicuda/src`):
C-H1 (gsp.c), C-H2 ×3 (dev.c ×2, tinynv.c), C-M4 ×2 (mmu.c, pt.c), C-M7 ×2, C-L4 ×3, C-L5, C-L6 ×2 (dev.c),
C-L11/D-L16 (pt.c); D-H3 ×2, D-M5 (submit.c), D-H4 ×2 (gpu.c, tinynv.c).

## Cut and deleted

- **fp8 / tensor unlock** (macuda `tensor_unlock.c`, `.h`, `tensor_unlock_state.h`): not imported. The cut sites are
  listed in `src/drv/tensor_cut.h`: flcn.c:396 (call replaced), gpu.c:46/:163 (cleanup), gpu.c:74-87 (retry), gpu.h:26-31
  (state). With `TINYNV_TENSOR_UNLOCK` unset the boot is what macuda's was with it unset. With it set, the open fails
  and says the path is not in libicuda (test_open_null checks this).
- **Rescue, watchdog, emergency clear** (`tinynv_gpu_rescue`, the SIGTERM/atexit quiesce chain, `tinynv_bmclear`):
  deleted. Under the accepted design the handler only marks and `_exit`s, icudad clears bus mastering, and teardown
  runs only in the opener through `icd_atexit_teardown`.
- **Not ported (src):** `pci_sysfs.c` (Linux only); `pci_tinygpu.c`, `pci_replay.c` (replaced by phase 1a);
  `tools/tinynv_bmclear.c`; `tinynv_smi`; `tinynv_rpc_stats_boot_done` (stats hook only).
- **Not ported (tests):** test_pci, test_tg_dead, test_tg_sigpipe, test_bmclear, test_watchdog, test_paths (.c/.sh),
  test_teardown_term/skip/lost, test_lost (rescue and TinyGPU-specific; `icd_lost` is covered by xporttest), test_hw_*
  (need the card), test_tensor_unlock_state, test_server_script.sh, test_headers (needs the NVIDIA source tree).

## Tests

`make test` and `make test-asan` run `libicuda/test/drv/run.sh` (plain build, then ASan/UBSan). Each run is `pass`,
`xfail <audit id>` (must fail, counted apart, and an unexpected pass fails the run), or a named skip for an input that
is not in this tree. Currently: **28 test programs built; 24 of them run, in 31 runs: 31 passed, 0 expected-fail, 0 failed, under both builds (ASan/UBSan with -fno-sanitize-recover; no sanitizer output in build-asan/drv-logs). 5 skipped:** test_global,
test_thread_limit (`ICUDA_NV_FIXTURES`), test_fw firmware half (`ICUDA_FW_DIR`), test_image (`ICUDA_NORM_CUBIN`),
test_dev (`ICUDA_TRACE`).

No test needed a module fix to pass, so nothing is marked expected-fail. That does not mean the findings are absent. It
means no offline test reaches them.

**Uncovered.** The replay trace for the boot is not in this tree, so test_dev skips. The adapted sites in flcn.c and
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
listed, untriaged, as C-SA1..6 and D-SA1..5 in `libicuda/test/drv/analyze-baseline-{C,D}.txt`. `analyze.sh` fails on
any finding not listed and on a listed one that has gone. Both were checked by negative control. A module fixes a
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
