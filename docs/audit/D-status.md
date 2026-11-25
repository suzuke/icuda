# Audit D: Fix Status in iCuda

Checked against the iCuda codebase on 2026-11-25 at `b85ca96`. The original audit is in
[D-execution.md](D-execution.md), written against macuda 4dfe821. The fixes were made during the module D port on
2026-11-20 and confirmed there by verifier passes. This document re-checks them against `b85ca96` and collects them in
one place. A fresh-context verifier attacked every high row on 2026-11-25 and checked the citations of the medium rows. H9's status and the notes on
H3, H5, M6 and the unload finding come from that check.

How this was checked: each fix commit was located, and then the current file was read to find the code that stops the
defect. Line numbers are those at `b85ca96`. Commit `150762c` stripped every code comment, so the `D-H*`/`D-M*` markers
that used to sit next to each fix are gone. Nothing was built or run for this document. The tests named below are
wired into `libicuda/test/drv/run.sh`, but their results were not re-measured here.

## Summary

| Severity | Total | Fixed | Not applicable | Open | Unverified |
|---|---|---|---|---|---|
| High | 9 | 7 | 0 | 2 | 0 |
| Medium | 7 | 5 | 0 | 2 | 0 |
| Low | 18 | — | — | — | — |

Lows were not checked one by one. The cubin lows (L1-L5, L17) were fixed with H2 (`ad04072`), and
[libicuda/docs/cubin.md](../../libicuda/docs/cubin.md) records them.

## High (7 fixed, 2 open)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| H1 | Crafted cubin writes host heap (image layout, relocations) | **FIXED** | `libicuda/src/exec/cubin.c:162-170`: the parser refuses any section whose `addr + size` or `size + max(align,128)` wraps, and any image whose layout bound exceeds `TINYNV_CUBIN_IMAGE_MAX` (256 MiB, `libicuda/src/bringup/cubin.h:78`). `libicuda/src/exec/cubin.c:228-237`: every relocation has `r_offset <= size(target) - 8` in its own section. `libicuda/src/exec/cubin.c:220-226`: the target must be named the same by `sh_info` and by name, must be PROGBITS, and must not be section 0. image.c also checks on its own: `libicuda/src/bringup/image.c:120` (`addr <= MAX && size <= MAX - addr`); `libicuda/src/bringup/image.c:89` (`grow` refuses past the bound, so the doubling cannot run away); `libicuda/src/bringup/image.c:344-345` (write target inside section and image, no sum formed); `libicuda/src/bringup/image.c:410` and `libicuda/src/bringup/image.c:416` (relocate). Commits `e17c2d8` (red), `ad04072`, `de355ff`. Tests: `test_cubin_malformed.c` (addrwrap, relocwrap, relaempty), `test_image_bounds.c`, `fuzz_cubin.c`. |
| H2 | Cubin parser reads out of bounds on a crafted section table | **FIXED** | `libicuda/src/exec/cubin.c:140` refuses `e_shentsize < 0x40`. `libicuda/src/exec/cubin.c:143-145` bounds `shnum` and `shstrndx`, and bounds the table with `span_ok` (`libicuda/src/exec/cubin.c:41`, `off <= len && size <= len - off`). `libicuda/src/exec/cubin.c:156` applies the same bound to every non-NOBITS section. NOBITS bytes are never read: `in_file` is checked before each read (`libicuda/src/exec/cubin.c:50`, `:199`, `:307`, `:314`, `:347`), and `tinynv_cubin_bytes` returns NULL for them (`libicuda/src/exec/cubin.c:367-371`). `str_at` checks the index against the table size (`libicuda/src/exec/cubin.c:49-53`). Commits `e17c2d8` (red), `ad04072`. Test: `test_cubin_malformed.c` (shent, offwrap, nobits). |
| H3 | Submission assumes transport writes always land; stale arena bytes can run | **FIXED** (on a stated premise) | `libicuda/src/exec/batch.c:22-26`: after the shadow push, `push_shadow` reads the session latch. `libicuda/src/exec/batch.c:250-252`: a failed push poisons before `tinynv_submit_stage`. `libicuda/src/exec/submit.c:255-258`: the ring entry and GP_PUT writes are each followed by a latch check, and `q->put` is not moved on failure. `libicuda/src/exec/submit.c:322-328`: a fence read that does not match fails the submit and rings no doorbell. `libicuda/src/exec/submit.c:338`: a failed doorbell fails. `libicuda/src/exec/submit.c:346-367`: the first failure sets a sticky `submit_broken`. Underneath: `libicuda/src/drv/err.c:61-63` latches the session LOST on any refused, full or failed MMIO access. TinyGPU BAR windows have no direct mapping (`libicuda/src/pci_tinygpu.c:124`), so every write returns a status. `common/tg_conn.c:217-221` latches the connection when a send misses its deadline, and nothing is sent after that. Commits `5cda801` (red), `6140346`. Tests: `test_submit_fail.c`, `test_exec_poison.c`, `test_xport_fail.c`. **Premise:** the client sees a failed or timed-out write. MMIO writes, however, are posted (`common/tg_conn.c:517-540`). Suppose the server or the connection silently drops a posted shadow write, and the GP_PUT write still lands. The fence (`libicuda/src/exec/submit.c:289-328`) checks only GP_PUT, so the doorbell rings and the engine runs stale arena bytes, which is H3 itself. The client cannot detect this. Whether the TinyGPU server or the dext can drop a write without dropping the connection cannot be determined from this repo. |
| H4 | Teardown frees host DMA before bus mastering is confirmed off | **FIXED** | The order in `libicuda/src/drv/tinynv.c:142-192`: drain (`:160`), `exec.torn_down` set (`:161`), waiters drained (`:175-186`), `tinynv_exec_put_down` (`:189`), then `tinynv_gpu_close` (`:192`). `tinynv_exec_put_down` (`libicuda/src/exec/timeline.c:780-987`) only prints, releases the keep-alive, and frees the host struct of a recording in progress (`libicuda/src/exec/graph.c:33`, `:51`, with `torn_down` set). Inside `tinynv_gpu_close` (`libicuda/src/exec/gpu.c:141-164`), the unload only writes; then comes the quiesce with its read-back (`libicuda/src/icd_core.c:323-332`); and `gsp_fini`/`flcn_fini` run only when it returns `ICD_BM_OFF` (`libicuda/src/exec/gpu.c:149-159`). The exec's own DMA buffers are never freed: they are deliberately leaked to the session's end. The failed-boot path `unmake_boot` (`libicuda/src/exec/gpu.c:46-60`) frees only after `reset_cold` has verified bus mastering off, before and after the reset (`libicuda/src/bringup/dev.c:357-359`, `libicuda/src/bringup/dev.c:375-378`). Commit `65fb5f1`. Tests: `test_exec_life.c` (teardown arm), `test_gpu_close.c`. |
| H5 | Mid-flush failure: stuck flag, dropped launches, no poisoned state | **OPEN** (partly fixed) | Fixed: `libicuda/src/exec/timeline.c:8-18` (sticky `poisoned` with its first cause) and `libicuda/src/exec/timeline.c:40-48` (`exi_refuse`, which also poisons a batch begun and never handed over). Build, copy, launch, graph and wait entry points call `exi_refuse` first (for example `libicuda/src/exec/copy.c:13`, `libicuda/src/exec/launch.c:205`, `libicuda/src/exec/timeline.c:189`). `libicuda/src/exec/flush.c:336-347` clears `in_chain_flush` on every exit and poisons a flush that took its chain. Commits `5cda801` (red), `6140346`, `c06fba8`, `6f78f73`. Test: `test_exec_poison.c`. **Remainder 1** (path confirmed by the verifier): the descriptor copy is staged under `defer_ring` (`libicuda/src/exec/flush.c:247-251`). A later failure then poisons, for example `libicuda/src/exec/batch.c:155-160`. `exi_poison` leaves `g->nstaged` alone; only `breaks()` clears it (`libicuda/src/exec/submit.c:350`). `cudaEventQuery` then goes through `libicuda/src/drv/tinynv.c:1244` to `libicuda/src/exec/timeline.c:184` and on to `exi_ring` with no `exi_refuse` in between, so the staged batch gets its doorbell (`tinynv_exec_reached_ce` at `libicuda/src/exec/timeline.c:174-179` is the same). This is the audit's "staged but not rung" bullet. GP_PUT was already written to USERD at stage time (`libicuda/src/exec/submit.c:257`), so this doorbell only hastens a batch that was already published. That batch was fully pushed, so this is not stale bytes. Also, `tinynv_event_query` returns OK on a poisoned exec rather than an error. **Remainder 2** (only with the opt-in `TINYNV_GRAPH_PACE`, `libicuda/src/exec/timeline.c:612`): the pacing returns at `libicuda/src/exec/graph.c:80`, `:84` and `:85` leave `defer_ring` set to 1 from the previous chain, so later submits skip their own doorbell (`libicuda/src/exec/batch.c:261`) until some wait rings. `:85` (a 2 s pacing timeout) also does not poison, so it leaves a replay half sent and the exec still unpoisoned. |
| H6 | Graph teardown frees recording memory while work may read it | **FIXED** | `libicuda/src/exec/graph.c:135`: `handed` is set before the seal's copy. `libicuda/src/exec/graph.c:36-41`: a handed recording is drained first, and a failed drain poisons and leaks it rather than pooling or freeing it. This covers the failed seal copy (`libicuda/src/exec/graph.c:136`) and the failed first launch (`libicuda/src/exec/graph.c:140`). Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c` (graph arms). |
| H7 | Local memory growth commits before allocating; engine may point at freed memory | **FIXED** | `libicuda/src/exec/launch.c:20-23`: the size is rounded in 64 bits and capped at `TINYNV_SLM_MAX_PER_THREAD`. `libicuda/src/exec/launch.c:31-33`: a failed allocation or idle commits nothing. `libicuda/src/exec/launch.c:37-40`: a failed configuration batch poisons and leaks both ranges. `libicuda/src/exec/launch.c:41-44`: `slm_per_thread` and the free of the old range come only after the batch is handed over. `libicuda/src/exec/launch.c:219-222`: `min_stack + 0x240` is added in 64 bits. Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c` (slm arms). |
| H8 | Failed module load unmaps the image with no idle | **FIXED** | `libicuda/src/exec/launch.c:65-80`: when the upload or zero fails, the load idles before `tinynv_exec_unload`. A failed idle poisons and leaks the image. Idle sends held inline uploads first (`libicuda/src/exec/timeline.c:498`, `libicuda/src/exec/flush.c:323-333`), so nothing is left aimed at the freed VA. Commits `1e0899e` (red), `bc83f52`, `6f78f73`. Test: `test_exec_life.c` (held arm). |
| H9 | Download-by-kernel races other threads on the stage buffer | **OPEN** (partly fixed) | Fixed, the cross-thread race: `libicuda/src/drv/tinynv.c:808-824` holds `g_lock` once from the stage claim, through the launch and a non-yielding idle, to the `memcpy` out. `libicuda/src/drv/tinynv.c:1323-1325`: `internal` is a parameter of the locked launch, not an unlocked flag flip. Commit `a1eb7a8`. Tests: `test_exec_threads.c`, `test_null_threads.c`. **Remainder** (the audit's own sub-defect): the kernel's write to stage 0 is still not recorded in `stage_pend`, and it corrupts data when the wait times out. Trigger: `TINYNV_DOWNLOAD_VIA_COMPUTE` on, with a kernel running longer than 30 s ahead of the download kernel. The idle at `libicuda/src/drv/tinynv.c:819` times out. That fails at `libicuda/src/exec/timeline.c:475` without poisoning. The stage was claimed with `stage_pend[0]` at 0 (`libicuda/src/exec/copy.c:81`) and stays 0. A later `cudaMemset` with a nonzero value claims stage 0 at once and fills its host buffer (`libicuda/src/drv/tinynv.c:1004-1009`). Its fill copy acquires the compute queue (`libicuda/src/exec/batch.c:169-176`), so it runs after the late kernel rewrites stage 0, and the destination is silently filled with the download's bytes. The default copy-engine download has the same shape (`libicuda/src/exec/copy.c:214-216`). A later upload using stage 0 (`libicuda/src/exec/copy.c:166-181`) then puts the unfinished download's bytes into the upload's destination. |

## Medium (5 fixed, 2 open)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| M1 | Size overflow in the allocation path | **FIXED** | `libicuda/src/drv/tinynv.c:646-651`: the slack pad is capped at 1 GB and `n + pad` is checked before it is formed. `libicuda/src/exec/tlsf.c:117` refuses size or alignment above 2^62 before any sum. `libicuda/src/bringup/mmu.c:19-24` (`tinynv_mm_size_ok`, 2^44) is applied at `libicuda/src/bringup/mmu.c:65`, `libicuda/src/bringup/mmu.c:183`, `libicuda/src/bringup/pt.c:490` and `libicuda/src/bringup/pt.c:553`. Commits `d8f8124` (red), `48d60f5`. Tests: `test_tlsf_bounds.c`, `test_mm_bounds.c`. |
| M2 | Launch geometry not validated | **FIXED** | `libicuda/src/drv/tinynv.c:1339-1341` refuses any zero dimension. `libicuda/src/drv/tinynv.c:1342-1357` forms the product in 64 bits and checks it against the bound. A product of three 32-bit values can still wrap 64 bits, for example (2^31, 2^31, 4). On the card, `libicuda/src/exec/qmd.c:71` then refuses any value wider than its field, and the block fields are at most 16 bits each (`libicuda/src/drv/nv_regs.h:2420-2426`), so every geometry that reaches the card has an exact product. The null device accepts that geometry, but it only prints the launch. Commits `d8f8124` (red), `48d60f5`. Test: `test_launch_geometry.c`. |
| M3 | Shared memory size wraps | **FIXED** | `libicuda/src/exec/launch.c:111-114`: the sum is formed in 64 bits and refused above `TINYNV_SMEM_MAX_CARVEOUT` (228 KB, `libicuda/src/exec/qmd.h:18`) before it is narrowed. Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c`. |
| M4 | Constant bank 0 geometry not checked against the slot | **FIXED** | Cubin half: `libicuda/src/exec/cubin.c:106-121` (each parameter inside `param_size`; `param_base + param_size <= const0_size`; parameters with no bank 0 refused). Exec half: `libicuda/src/exec/launch.c:139-140` clamps `constbuf_size[0]` to the slot. `libicuda/src/exec/launch.c:225-227` bounds parameters to 64 KB. `libicuda/src/drv/tinynv.c:1335-1336` bounds `params_len` by `param_size`. Commits `e17c2d8`/`ad04072` (cubin), `1e0899e`/`bc83f52` (exec). Tests: `test_cubin_malformed.c`, `test_exec_life.c`. |
| M5 | GPFIFO ring has no capacity check | **OPEN** (deferred with a bound) | `libicuda/src/exec/submit.c:239-262`: `raw_stage` writes slot `put % entries` with no comparison against the consumer. The only limit, at `libicuda/src/exec/submit.c:244`, is the staged-batch array. The deferral (`0391dc5`) argues the ring cannot fill today. Each ring has 0x10000 entries (`libicuda/src/bringup/gsp.c:1204`, `:1205`, `:1210`). Batches come from a 512 KB command region (`libicuda/src/exec/exec_internal.h:50`) whose laps wait for the engine, and each batch is at least about 40 dwords, so at most about 3,300 batches are outstanding. CE batches are bounded by 64 slots (`libicuda/src/exec/exec.h:361`). That bound is a property of today's sizes, and no code enforces it. The deferral text was in a `submit.c` comment that `150762c` removed, so it now survives only in commit `0391dc5`. |
| M6 | `g_lock` held across waits of up to 30 s | **OPEN** (partly fixed) | Fixed: top-level synchronisation gives the lock up while it polls (`libicuda/src/exec/timeline.c:195-196`, `libicuda/src/exec/timeline.c:342-351`). That covers stream sync, event sync and stream-wait-event (`libicuda/src/drv/tinynv.c:1199`, `:1236`, `:1289`), and the teardown drains such waiters (`libicuda/src/drv/tinynv.c:175-186`). Commits `a1eb7a8`, `6f78f73`. Tests: `test_exec_threads.c` (yield, needswait), `test_null_threads.c`. Still held across bounded waits: `cudaMemcpy` device-to-host (`libicuda/src/drv/tinynv.c:941` into `libicuda/src/exec/copy.c:215`); the download-by-kernel idle (`libicuda/src/drv/tinynv.c:819`, up to 30 s); stage claims (`libicuda/src/exec/copy.c:82`); `tinynv_exec_zero`'s idle (`libicuda/src/exec/copy.c:235`); arena laps (`libicuda/src/exec/batch.c:97-101`); the CE host wait (`libicuda/src/exec/copy.c:41`); graph pacing (`libicuda/src/exec/graph.c:78-86`, 2 s); local-memory growth (`libicuda/src/exec/launch.c:33`); a failed load's idle (`libicuda/src/exec/launch.c:71`); `cudaFree` (`libicuda/src/drv/tinynv.c:726`); the exit teardown's drain (`libicuda/src/drv/tinynv.c:160`); and the whole boot (`libicuda/src/drv/tinynv.c:334-341`). `exi_ce_wait` never yields (`libicuda/src/exec/timeline.c:101-124`). With CE routing on, the top-level waits also hold the lock in their CE leg (`libicuda/src/drv/tinynv.c:1237`, `:1290`; `libicuda/src/exec/timeline.c:506`). Each wait is bounded; the boot is longer. The "forever" case rests on transport RPC deadlines (A-B H2), not re-checked here. |
| M7 | `tinynv_cubin_global` can return an offset outside the module | **FIXED** | `libicuda/src/exec/cubin.c:206-210`: the parser refuses an object symbol unless `value <= size && sz <= size - value`. `libicuda/src/bringup/image.c:468` repeats that check. `libicuda/src/drv/tinynv.c:551-553` and `libicuda/src/drv/tinynv.c:565-567` bound the answer against the laid-out length before handing out a pointer. `libicuda/src/exec/cubin.c:174-178` refuses an addressed empty section, the one layout that could put an in-section offset past the image. Commits `e17c2d8` (red), `ad04072`, `de355ff`. Test: `test_cubin_malformed.c` (globalwrap, globalnowhere). |

## Open and unverified items

### Findings

- **H5** (open, partly fixed). Remainder 1: a batch staged before a failure can still be rung through
  `tinynv_exec_reached` and `tinynv_exec_reached_ce` (`libicuda/src/exec/timeline.c:174-186`), and `cudaEventQuery`
  reports OK on a poisoned exec. Remainder 2: with `TINYNV_GRAPH_PACE` on, `libicuda/src/exec/graph.c:80-85` leaves
  `defer_ring` set, and `:85` leaves a half-sent replay with the exec unpoisoned.
  - To close: have both `reached` functions refuse while poisoned (call `exi_refuse` first), or drop `g->nstaged` when
    the exec is poisoned. Reset `defer_ring` on the pacing returns and poison the 2 s timeout. Then add
    `test_exec_poison.c` arms: stage under `defer_ring`, fail, query, and expect an error and no doorbell.
  - Card: not needed. The fake exec harness can count doorbells.
- **H9** (open, partly fixed): after a timed-out wait, stage 0 is reused while a late kernel or copy may still write
  it (`libicuda/src/drv/tinynv.c:819`, `libicuda/src/exec/copy.c:214-216`, `libicuda/src/exec/timeline.c:475`).
  - To close: poison the exec when a wait times out, or record the download's write to stage 0 in `stage_pend`
    (`stage_pend[0] = ex->q_last[0]` or `[1]` before the idle) so the next claimant waits for it. Add a fake-exec
    test: a timed-out download, then a memset and an upload, checking the bytes.
  - Card: not needed for the code change.
- **M5** (open, deferred with a bound): the ring has no free-slot check (`libicuda/src/exec/submit.c:239-262`).
  - To close: record the timeline value each ring slot carries, and wait (bounded) for it before reusing the slot. A
    model test (`test_ring_capacity`) can run offline.
  - Card: needed only for a check based on GP_GET, because whether GP_GET advances on this backend has not been
    measured.
- **M6** (open, partly fixed): the lock-held waits listed in the M6 row.
  - To close: release `g_lock` in those waits. The `exec.h` note from `6f78f73` (now stripped) says the state they
    hold (a begun batch, a claimed stage, a taken chain) would have to be made safe to share, which is a redesign of
    the copy and launch paths. A lesser step is to make `exi_ce_wait` yield on the top-level paths.
  - Card: not needed for the code change, which `test_exec_threads.c` can cover. Needed to measure the stall in
    practice.
- **H3 premise** (unresolved, H3 stays FIXED): the fix assumes no posted MMIO write is silently dropped while the
  connection stays up. A dropped shadow write followed by a GP_PUT write that lands passes the GP_PUT-only fence
  (`libicuda/src/exec/submit.c:289-328`) and runs stale arena bytes.
  - To close: either a documented guarantee from the TinyGPU server or dext that a write it cannot perform ends the
    session, or a fence that also covers the pushed bytes (for example, read back a checksum word written last in the
    shadow).
  - Card: yes, or a server-side guarantee.

### "Needs a human security review" in D-execution.md

1. **The shared GPU VA space** (also "GPU MMU fault → host impact" in [E-F-status.md](E-F-status.md)): **still open**.
   - Driver memory and application memory share one page table. There is one `root_page_table`
     (`libicuda/src/bringup/mmu.c:244`). Every mapping goes into it (`libicuda/src/bringup/pt.c:508`, `:542`, `:592`,
     `:621`). The ring, arena and semaphore page are allocated from the same `mm` as `cudaMalloc`
     (`libicuda/src/exec/timeline.c:657`, `:703-704`; `libicuda/src/drv/tinynv.c:652`).
   - So a kernel can write the driver's pushbuffers. It is still not known whether a corrupted pushbuffer can drive
     the copy engine into physical-mode DMA.
   - To close: a human decision on a separate address space or a privileged channel, informed by a card experiment.
   - Card: yes.
2. **The DMA free rule (H4)**: **still open** as a design question.
   - The code implements the rule: bus mastering cleared, then PCI_COMMAND read back (`libicuda/src/icd_core.c:323-332`).
   - Not decided: whether that is sufficient for the dext to unmap, or whether an FLR or GSP acknowledgement must also
     be waited for.
   - Today's TinyGPU backend still never unmaps on a free; `tgb_dma_free` drops only the client's page list
     (`libicuda/src/pci_tinygpu.c:181-186`). The rule matters once a backend really unmaps.
   - To close: a human review against the dext's unmap path.
   - Card: yes, to test a late DMA after quiesce.
3. **The exec.c split**: **done**. `exec.c` is now `timeline.c`, `batch.c`, `flush.c`, `copy.c`, `graph.c`,
   `launch.c` and `diag.c` under `libicuda/src/exec/`, with shared state in `libicuda/src/exec/exec_internal.h`.
   `libicuda/docs/port-status.md:31` ("`exec.c` is not split") and the `exec/exec.c` row at
   `libicuda/docs/port-status.md:48` are out of date.

### Items carried from libicuda/docs/port-status.md

| Source | Item | Status at `b85ca96` |
|---|---|---|
| port-status.md:169-171 | D-M6 "not fixed" | Out of date in detail: the top-level waits now yield. Right in conclusion: M6 is still open (see above). |
| port-status.md:97-103 | AUDIT markers D-H3 ×2, D-M5, D-H4 ×3, D-M6 | The markers are gone (`150762c`). H3 and H4 are fixed; M5 and M6 are open, as above. |
| port-status.md:185 | Per-thread error slot: the first cause can be overwritten | Marked done there (`test_err_slot.c`). The pinned cause is in `libicuda/src/drv/err.c:17-43`. |
| port-status.md:186 | A refused read can return success | Module C; its status is in `docs/audit/C-bringup.md`. Not re-checked here. |
| port-status.md:187 | Config statuses turned into values, including gpu.c:149 (D-H4) | The D part is fixed: `libicuda/src/exec/gpu.c:144-146` and `libicuda/src/exec/gpu.c:160-162` report a failed unload (`test_gpu_close.c`). The rest is module C. |
| port-status.md:188-191 | Fixes covered only by reading: gpu.c unload poll, tinynv.c teardown registration | Still untested. The poll is now `libicuda/src/exec/gpu.c:120-122`; it needs a card and a chain-of-trust unload. The registration is now `libicuda/src/drv/tinynv.c:253-257`; it needs mock_tg plus icudad. |
| port-status.md:192 | `tinynv_device_cc` makes 2 BAR0 reads with the fp8 knob set | Still so (`libicuda/src/drv/tinynv.c:436`); reads only, no device state change. |
| port-status.md:194 | 2026-11-22 follow-up: stale abandoned-batch cause | Fixed: `libicuda/src/exec/timeline.c:43-46` no longer attaches an unrelated earlier error (`5b11f9c`, `test_exec_poison.c`). |
| port-status.md:196-199 | "Module D, open after the third verification (all six items confirmed)" | The heading says six items, but only three bullets are listed under it. They follow in the next three rows. |
| port-status.md:197 | CE bring-up wait on a lost GPU falls back and returns 0 | Fixed: `libicuda/src/exec/copy.c:286-297` poisons and returns -1 (`5b11f9c`, `test_ce_route.c`). |
| port-status.md:198 | Failed opens leave the sole-session count raised | Fixed: `icd_dev_discard` (`libicuda/src/icd_core.c:147`) on the failed open paths (`libicuda/src/pci_tinygpu.c:280`, `libicuda/src/pci_tinygpu.c:329`) (`5b11f9c`). |
| port-status.md:199 | Card-only: GP_PUT already in USERD after a failed submit | Still open, card only. The batch it points to was fully pushed, so this is not H3's stale-bytes case. Whether the engine fetches it without a doorbell is not known. |
| port-status.md:216 | `err_len` printed as a record length | Not re-checked; the print is now `libicuda/src/exec/timeline.c:373` (report text only). |
| port-status.md:217 | `tinynv.c:737` `n + slack` unchecked | Fixed with M1 (`libicuda/src/drv/tinynv.c:646-651`). |
| port-status.md:218 | L10: boot retry should return boot images' VRAM | Not checked (low). |
| port-status.md:241 | `tinynv_tlsf_release` walks the whole block list per free | Still so (`libicuda/src/exec/tlsf.c:150-151`); performance only. |
| port-status.md:247 | R2: duplicate OBJECT symbol names | Fixed: `libicuda/src/bringup/image.c:441-446` refuses duplicates (`5b11f9c`). |

## Found during this check, not in the audit

- **Module unload runs without `g_lock`: OPEN.**
  - What happens: `tinynv_module_unload` drains and unmaps without the lock (`libicuda/src/drv/tinynv.c:507-530`;
    `module_drained` calls `tinynv_exec_idle` at `libicuda/src/drv/tinynv.c:509`).
  - How it is reached: `__cudaUnregisterFatBinary` (`shim/cudart/cudart.c:297`, unload at `:307`), for example on
    `dlclose`.
  - Consequence: if another thread is between `exi_batch_begin` and its submit (`batch_open > 0`), the unload poisons
    the exec as "a batch was begun and never handed over". Otherwise `flush_chain` races that thread's chain and arena
    state, and the `vmap_free` in `tinynv_exec_unload` runs concurrently with its mm and TLSF calls.
  - Window: on a normal exit the atexit teardown runs first and sets `torn_down`, so the window is an unload in
    mid-run.
  - Origin: macuda is the same (`cuda-shim/libtinynv/src/tinynv.c:592-616` at 4dfe821), so this predates the port. It
    breaks the audit's assumption that `g_lock` serialises every exec call except H9's.
  - Card: not needed for the code change (take `g_lock` around the drain and the unmap).
- **A timed-out wait does not poison** (`libicuda/src/exec/timeline.c:475`). Work that wait was for may still be
  running, and its bookkeeping is then reused. That is the root of the H9 remainder.
- **`tinynv_exec_fini` frees without a quiesce.** `libicuda/src/exec/timeline.c:990-1009` still frees every exec DMA
  buffer with no quiesce. No caller in `libicuda/src`, `shim`, `icudad` or `common` uses it today. A future caller
  would reintroduce H4.
