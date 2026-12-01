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

Update 2026-11-25, later the same day: H5's two remainders, H9's remainder and the unload finding were open at the
check and were fixed the same day on branch `fix/audit-d-open`, each with a red test committed first. A fresh
verifier then ran those fixes and found two counterexamples, also fixed with red tests first: the unload blocked
forever in a forked child, and H9 still had its hole under `TINYNV_SYNC`. The H5 row and the entries under
"Found during this check" cite line numbers at `eb16387`. The H9 and M6 rows cite line numbers at `e7677ff`
(fix/alloc-zero, 2026-11-26), each measured there with `grep -n`. Every other line number is still at `b85ca96`. The tests were run at `eb16387`: `make gate` passed (reduced: no boot-trace replay, 5
CUDA 12.8 fixtures missing; driver tests 73 runs, 73 passed, 11 skipped), and `make test-tsan` passed.

## Summary

| Severity | Total | Fixed | Not applicable | Open | Unverified |
|---|---|---|---|---|---|
| High | 9 | 9 | 0 | 0 | 0 |
| Medium | 7 | 5 | 0 | 2 | 0 |
| Low | 18 | — | — | — | — |

Lows were not checked one by one. The cubin lows (L1-L5, L17) were fixed with H2 (`ad04072`), and
[libicuda/docs/cubin.md](../../libicuda/docs/cubin.md) records them.

## High (9 fixed)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| H1 | Crafted cubin writes host heap (image layout, relocations) | **FIXED** | `libicuda/src/exec/cubin.c:162-170`: the parser refuses any section whose `addr + size` or `size + max(align,128)` wraps, and any image whose layout bound exceeds `TINYNV_CUBIN_IMAGE_MAX` (256 MiB, `libicuda/src/bringup/cubin.h:78`). `libicuda/src/exec/cubin.c:228-237`: every relocation has `r_offset <= size(target) - 8` in its own section. `libicuda/src/exec/cubin.c:220-226`: the target must be named the same by `sh_info` and by name, must be PROGBITS, and must not be section 0. image.c also checks on its own: `libicuda/src/bringup/image.c:120` (`addr <= MAX && size <= MAX - addr`); `libicuda/src/bringup/image.c:89` (`grow` refuses past the bound, so the doubling cannot run away); `libicuda/src/bringup/image.c:344-345` (write target inside section and image, no sum formed); `libicuda/src/bringup/image.c:410` and `libicuda/src/bringup/image.c:416` (relocate). Commits `e17c2d8` (red), `ad04072`, `de355ff`. Tests: `test_cubin_malformed.c` (addrwrap, relocwrap, relaempty), `test_image_bounds.c`, `fuzz_cubin.c`. |
| H2 | Cubin parser reads out of bounds on a crafted section table | **FIXED** | `libicuda/src/exec/cubin.c:140` refuses `e_shentsize < 0x40`. `libicuda/src/exec/cubin.c:143-145` bounds `shnum` and `shstrndx`, and bounds the table with `span_ok` (`libicuda/src/exec/cubin.c:41`, `off <= len && size <= len - off`). `libicuda/src/exec/cubin.c:156` applies the same bound to every non-NOBITS section. NOBITS bytes are never read: `in_file` is checked before each read (`libicuda/src/exec/cubin.c:50`, `:199`, `:307`, `:314`, `:347`), and `tinynv_cubin_bytes` returns NULL for them (`libicuda/src/exec/cubin.c:367-371`). `str_at` checks the index against the table size (`libicuda/src/exec/cubin.c:49-53`). Commits `e17c2d8` (red), `ad04072`. Test: `test_cubin_malformed.c` (shent, offwrap, nobits). |
| H3 | Submission assumes transport writes always land; stale arena bytes can run | **FIXED** (on a stated premise) | `libicuda/src/exec/batch.c:22-26`: after the shadow push, `push_shadow` reads the session latch. `libicuda/src/exec/batch.c:250-252`: a failed push poisons before `tinynv_submit_stage`. `libicuda/src/exec/submit.c:255-258`: the ring entry and GP_PUT writes are each followed by a latch check, and `q->put` is not moved on failure. `libicuda/src/exec/submit.c:322-328`: a fence read that does not match fails the submit and rings no doorbell. `libicuda/src/exec/submit.c:338`: a failed doorbell fails. `libicuda/src/exec/submit.c:346-367`: the first failure sets a sticky `submit_broken`. Underneath: `libicuda/src/drv/err.c:61-63` latches the session LOST on any refused, full or failed MMIO access. TinyGPU BAR windows have no direct mapping (`libicuda/src/pci_tinygpu.c:124`), so every write returns a status. `common/tg_conn.c:217-221` latches the connection when a send misses its deadline, and nothing is sent after that. Commits `5cda801` (red), `6140346`. Tests: `test_submit_fail.c`, `test_exec_poison.c`, `test_xport_fail.c`. **Premise:** the client sees a failed or timed-out write. MMIO writes, however, are posted (`common/tg_conn.c:517-540`). Suppose the server or the connection silently drops a posted shadow write, and the GP_PUT write still lands. The fence (`libicuda/src/exec/submit.c:289-328`) checks only GP_PUT, so the doorbell rings and the engine runs stale arena bytes, which is H3 itself. The client cannot detect this. Whether the TinyGPU server or the dext can drop a write without dropping the connection cannot be determined from this repo. |
| H4 | Teardown frees host DMA before bus mastering is confirmed off | **FIXED** | The order in `libicuda/src/drv/tinynv.c:142-192`: drain (`:160`), `exec.torn_down` set (`:161`), waiters drained (`:175-186`), `tinynv_exec_put_down` (`:189`), then `tinynv_gpu_close` (`:192`). `tinynv_exec_put_down` (`libicuda/src/exec/timeline.c:780-987`) only prints, releases the keep-alive, and frees the host struct of a recording in progress (`libicuda/src/exec/graph.c:33`, `:51`, with `torn_down` set). Inside `tinynv_gpu_close` (`libicuda/src/exec/gpu.c:141-164`), the unload only writes; then comes the quiesce with its read-back (`libicuda/src/icd_core.c:323-332`); and `gsp_fini`/`flcn_fini` run only when it returns `ICD_BM_OFF` (`libicuda/src/exec/gpu.c:149-159`). The exec's own DMA buffers are never freed: they are deliberately leaked to the session's end. The failed-boot path `unmake_boot` (`libicuda/src/exec/gpu.c:46-60`) frees only after `reset_cold` has verified bus mastering off, before and after the reset (`libicuda/src/bringup/dev.c:357-359`, `libicuda/src/bringup/dev.c:375-378`). Commit `65fb5f1`. Tests: `test_exec_life.c` (teardown arm), `test_gpu_close.c`. |
| H5 | Mid-flush failure: stuck flag, dropped launches, no poisoned state | **FIXED** (two remainders were open at the 2026-11-25 check; fixed the same day) | Fixed in the port: `libicuda/src/exec/timeline.c:8-18` (sticky `poisoned` with its first cause) and `libicuda/src/exec/timeline.c:42-50` (`exi_refuse`, which also poisons a batch begun and never handed over). Build, copy, launch, graph and wait entry points call `exi_refuse` first (for example `libicuda/src/exec/copy.c:13`, `libicuda/src/exec/launch.c:205`, `libicuda/src/exec/timeline.c:191`). `libicuda/src/exec/flush.c:336-347` clears `in_chain_flush` on every exit and poisons a flush that took its chain. Commits `5cda801` (red), `6140346`, `c06fba8`, `6f78f73`. **Remainder 1, as found at the check:** a descriptor copy staged under `defer_ring` (`libicuda/src/exec/flush.c:247-251`) before a later failure (for example `libicuda/src/exec/batch.c:155-160`) got its doorbell from `cudaEventQuery` through `tinynv_exec_reached` or `tinynv_exec_reached_ce`, which did not refuse, and the query reported OK on the poisoned exec. **Fixed:** `exi_ring` and `exi_ring_complete` refuse while the exec is poisoned (`libicuda/src/exec/timeline.c:27-28`, `:34-35`). Every exec ring that is not part of a batch's own submit goes through them: the queries, `tinynv_exec_wait_ce`, the CE leg of an idle (`libicuda/src/exec/timeline.c:508`) and graph pacing. A batch's own submit rings through the submit path directly (`libicuda/src/exec/batch.c:257-263`, `exi_submit` at `libicuda/src/exec/timeline.c:21-26`), and it is reached only after its entry point's `exi_refuse`. So nothing is rung after the poison. Both `reached` functions call `exi_refuse` first (`libicuda/src/exec/timeline.c:176-177`, `:184-185`), so `tinynv_event_query` (`libicuda/src/drv/tinynv.c:1254-1256`) returns `TINYNV_ERR_DRIVER` with the poison's cause. GP_PUT of the staged batch is still written at stage time (`libicuda/src/exec/submit.c:257`); whether the engine fetches it without a doorbell is the card-only item under "Items carried" below. One query path still answered OK on a poisoned exec at this check: an event whose `value` and `ce` are both 0 (`libicuda/src/drv/tinynv.c:1253` at `b85ca96`). Fixed 2026-12-01 (commits `9d125a9` red, `7560b56`); see "Found during this check". **Remainder 2, as found:** with `TINYNV_GRAPH_PACE`, the pacing returns left `defer_ring` set, and the 2 s timeout left a replay half sent without poisoning. **Fixed:** `defer_ring` is cleared before the pacing ring (`libicuda/src/exec/graph.c:80`), and a failed health check or the timeout poisons, naming how many chains were handed over (`libicuda/src/exec/graph.c:90`, `:94-95`). Commits `d702b3c` (red), `ebce841`. Tests: `test_exec_poison.c` (all arms, and `staged`), `test_exec_life.c` (`pace`). |
| H6 | Graph teardown frees recording memory while work may read it | **FIXED** | `libicuda/src/exec/graph.c:135`: `handed` is set before the seal's copy. `libicuda/src/exec/graph.c:36-41`: a handed recording is drained first, and a failed drain poisons and leaks it rather than pooling or freeing it. This covers the failed seal copy (`libicuda/src/exec/graph.c:136`) and the failed first launch (`libicuda/src/exec/graph.c:140`). Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c` (graph arms). |
| H7 | Local memory growth commits before allocating; engine may point at freed memory | **FIXED** | `libicuda/src/exec/launch.c:20-23`: the size is rounded in 64 bits and capped at `TINYNV_SLM_MAX_PER_THREAD`. `libicuda/src/exec/launch.c:31-33`: a failed allocation or idle commits nothing. `libicuda/src/exec/launch.c:37-40`: a failed configuration batch poisons and leaks both ranges. `libicuda/src/exec/launch.c:41-44`: `slm_per_thread` and the free of the old range come only after the batch is handed over. `libicuda/src/exec/launch.c:219-222`: `min_stack + 0x240` is added in 64 bits. Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c` (slm arms). |
| H8 | Failed module load unmaps the image with no idle | **FIXED** | `libicuda/src/exec/launch.c:65-80`: when the upload or zero fails, the load idles before `tinynv_exec_unload`. A failed idle poisons and leaks the image. Idle sends held inline uploads first (`libicuda/src/exec/timeline.c:498`, `libicuda/src/exec/flush.c:323-333`), so nothing is left aimed at the freed VA. Commits `1e0899e` (red), `bc83f52`, `6f78f73`. Test: `test_exec_life.c` (held arm). |
| H9 | Download-by-kernel races other threads on the stage buffer | **FIXED** (the remainder was open at the 2026-11-25 check; fixed the same day; a second hole under `TINYNV_SYNC`, found by the verifier of that fix, fixed the same day; verified only on the fake exec, not on the card) | Fixed in the port, the cross-thread race: `libicuda/src/drv/tinynv.c:829-845` holds `g_lock` once from the stage claim, through the launch and a non-yielding drain, to the `memcpy` out. `libicuda/src/drv/tinynv.c:1344`: `internal` is a parameter of the locked launch, not an unlocked flag flip. Commit `a1eb7a8`. Tests: `test_exec_threads.c`, `test_null_threads.c`. **Remainder, as found at the check** (the audit's own sub-defect): a wait that times out fails without poisoning (`libicuda/src/exec/timeline.c:477`). After it, stage 0 was handed out again while late work could still write or read it. The kernel download never recorded its kernel in `stage_pend`. The copy-engine download cleared `stage_pend[0]` only after its idle, and that idle could fail. A later nonzero `cudaMemset` (`libicuda/src/drv/tinynv.c:1025-1030`) or upload chunk 0 then took stage 0 at once, and the late write landed in its bytes. `tinynv_exec_zero` has the same shape on the read side: its copies read the zeroed stage after its idle, and an upload could refill the stage first (that was its shape at the check; since fix/alloc-zero only its first copy reads the stage, see below). That case was found while fixing. **Fixed** (the check's option of recording the work, not poisoning on a timeout): `tinynv_exec_stage_idle` (`libicuda/src/exec/copy.c:92-98`) flushes and sets `stage_pend[0]` to the last reserved timeline value. It then waits, and clears the mark only if the wait succeeds. The kernel download (`libicuda/src/drv/tinynv.c:840`), `tinynv_exec_download` (`libicuda/src/exec/copy.c:222`) and `tinynv_exec_zero` (`libicuda/src/exec/copy.c:238`) drain through it. The zero drains right after its one copy out of the stage (`libicuda/src/exec/copy.c:237`); its later copies (`libicuda/src/exec/copy.c:240-243`) read the allocation's own zeroed first chunk, not the stage, and it ends in a whole-device idle (`libicuda/src/exec/copy.c:244`). The claimants of stage 0 wait in `stage_claim` (`libicuda/src/exec/copy.c:75-85`), which fails without poisoning after 30 s and keeps the mark: upload chunk 0 (`libicuda/src/exec/copy.c:173`), `tinynv_exec_zero` (`libicuda/src/exec/copy.c:235`), and through `tinynv_exec_stage_claim` the kernel download (`libicuda/src/drv/tinynv.c:834`) and the nonzero memset (`libicuda/src/drv/tinynv.c:1025`). Uploads (`libicuda/src/exec/copy.c:191`) and the nonzero memset (`libicuda/src/drv/tinynv.c:1034`) record their copies the same way. `tinynv_exec_download` does not go through `stage_claim`: before its copy writes stage 0 (`libicuda/src/exec/copy.c:221`) it waits only for `stage_pend_ce[0]` (`libicuda/src/exec/copy.c:217-220`). The host does not wait there for a mark that an earlier failure left on stage 0; whether the GPU orders the download's copy after that work was not checked. When a kernel only runs long, the call that timed out still fails, as before; the next claimant waits for that kernel to finish. The check's suggested `stage_pend[0] = ex->q_last[0]` would not have covered the kernel: the kernel is still in the unflushed chain, `q_last[0]` moves only at flush, and `exi_sem_reached` clamps to `q_last`. Commits `1f63cc0` (red), `7015e62`. **Second hole, found by the verifier of that fix** (`TINYNV_SYNC=1`): `exi_submit_batch` then waits for every batch (`libicuda/src/exec/batch.c:292`), and a timeout fails the copy without poisoning. The download (`libicuda/src/exec/copy.c:221`) and the zero (then a loop of copies out of the stage; now its one such copy, `libicuda/src/exec/copy.c:237`) returned before `tinynv_exec_stage_idle`, an upload chunk (`libicuda/src/exec/copy.c:188`) returned before it set `stage_pend`, and the nonzero memset (`libicuda/src/drv/tinynv.c:1034`) set it only on success. `stage_pend[0]` stayed 0, and the next claimant took stage 0 at once. **Fixed:** at those four sites a failed copy sets `stage_pend` to `ex->reserved`, as `tinynv_exec_stage_idle` does before its wait. `ex->reserved` is not below an existing mark, except after a rebase (`libicuda/src/exec/batch.c:48-52`), which sets it to 0 without clearing `stage_pend`; the rebase follows only a successful idle, and the wait clamps to `q_last` (`libicuda/src/exec/timeline.c:79-89`), so the old mark counts as reached. A launch under sync is not affected: its sync wait is inside the flush, and a failed flush poisons (`libicuda/src/exec/flush.c:336-347`). Commits `dbe78fe` (red), `eb16387`. Tests: `test_exec_life.c` (`dlstage`, `zerostage`, `kstage`, `syncdl`, `synczero`, `syncup`). The memset site is fixed by reading only; the fake exec does not reach it. None of this was run on the card: every arm plays the late work with a thread on the fake exec. |

## Medium (5 fixed, 2 open)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| M1 | Size overflow in the allocation path | **FIXED** | `libicuda/src/drv/tinynv.c:646-651`: the slack pad is capped at 1 GB and `n + pad` is checked before it is formed. `libicuda/src/exec/tlsf.c:117` refuses size or alignment above 2^62 before any sum. `libicuda/src/bringup/mmu.c:19-24` (`tinynv_mm_size_ok`, 2^44) is applied at `libicuda/src/bringup/mmu.c:65`, `libicuda/src/bringup/mmu.c:183`, `libicuda/src/bringup/pt.c:490` and `libicuda/src/bringup/pt.c:553`. Commits `d8f8124` (red), `48d60f5`. Tests: `test_tlsf_bounds.c`, `test_mm_bounds.c`. |
| M2 | Launch geometry not validated | **FIXED** | `libicuda/src/drv/tinynv.c:1339-1341` refuses any zero dimension. `libicuda/src/drv/tinynv.c:1342-1357` forms the product in 64 bits and checks it against the bound. A product of three 32-bit values can still wrap 64 bits, for example (2^31, 2^31, 4). On the card, `libicuda/src/exec/qmd.c:71` then refuses any value wider than its field, and the block fields are at most 16 bits each (`libicuda/src/drv/nv_regs.h:2420-2426`), so every geometry that reaches the card has an exact product. The null device accepts that geometry, but it only prints the launch. Commits `d8f8124` (red), `48d60f5`. Test: `test_launch_geometry.c`. |
| M3 | Shared memory size wraps | **FIXED** | `libicuda/src/exec/launch.c:111-114`: the sum is formed in 64 bits and refused above `TINYNV_SMEM_MAX_CARVEOUT` (228 KB, `libicuda/src/exec/qmd.h:18`) before it is narrowed. Commits `1e0899e` (red), `bc83f52`. Test: `test_exec_life.c`. |
| M4 | Constant bank 0 geometry not checked against the slot | **FIXED** | Cubin half: `libicuda/src/exec/cubin.c:106-121` (each parameter inside `param_size`; `param_base + param_size <= const0_size`; parameters with no bank 0 refused). Exec half: `libicuda/src/exec/launch.c:139-140` clamps `constbuf_size[0]` to the slot. `libicuda/src/exec/launch.c:225-227` bounds parameters to 64 KB. `libicuda/src/drv/tinynv.c:1335-1336` bounds `params_len` by `param_size`. Commits `e17c2d8`/`ad04072` (cubin), `1e0899e`/`bc83f52` (exec). Tests: `test_cubin_malformed.c`, `test_exec_life.c`. |
| M5 | GPFIFO ring has no capacity check | **OPEN** (deferred with a bound) | `libicuda/src/exec/submit.c:239-262`: `raw_stage` writes slot `put % entries` with no comparison against the consumer. The only limit, at `libicuda/src/exec/submit.c:244`, is the staged-batch array. The deferral (`0391dc5`) argues the ring cannot fill today. Each ring has 0x10000 entries (`libicuda/src/bringup/gsp.c:1204`, `:1205`, `:1210`). Batches come from a 512 KB command region (`libicuda/src/exec/exec_internal.h:50`) whose laps wait for the engine, and each batch is at least about 40 dwords, so at most about 3,300 batches are outstanding. CE batches are bounded by 64 slots (`libicuda/src/exec/exec.h:361`). That bound is a property of today's sizes, and no code enforces it. The deferral text was in a `submit.c` comment that `150762c` removed, so it now survives only in commit `0391dc5`. |
| M6 | `g_lock` held across waits of up to 30 s | **OPEN** (partly fixed) | Fixed: top-level synchronisation gives the lock up while it polls (`libicuda/src/exec/timeline.c:197-198`, `libicuda/src/exec/timeline.c:344-353`). That covers stream sync, event sync and stream-wait-event (`libicuda/src/drv/tinynv.c:1220`, `:1257`, `:1310`), and the teardown drains such waiters (`libicuda/src/drv/tinynv.c:176-187`). Commits `a1eb7a8`, `6f78f73`. Tests: `test_exec_threads.c` (yield, needswait), `test_null_threads.c`. Still held across bounded waits: `cudaMemcpy` device-to-host (`libicuda/src/drv/tinynv.c:962` into `libicuda/src/exec/copy.c:214-222`); the download-by-kernel drain (`libicuda/src/drv/tinynv.c:840`, up to 30 s); stage claims (`libicuda/src/exec/copy.c:82`); `tinynv_exec_zero`'s claim, drain and idle (`libicuda/src/exec/copy.c:235`, `:238`, `:244`); arena laps (`libicuda/src/exec/batch.c:97-101`); the CE host wait (`libicuda/src/exec/copy.c:41`); graph pacing (`libicuda/src/exec/graph.c:78-96`, 2 s); local-memory growth (its zero, `libicuda/src/exec/launch.c:31`, then `:33`); a failed load's idle (`libicuda/src/exec/launch.c:71`); `cudaMalloc` (below) and `cudaFree` (`libicuda/src/drv/tinynv.c:746`); the exit teardown's drain (`libicuda/src/drv/tinynv.c:161`); and the whole boot (`libicuda/src/drv/tinynv.c:335-342`). `exi_ce_wait` never yields (`libicuda/src/exec/timeline.c:103-126`). With CE routing on, the top-level waits also hold the lock in their CE leg (`libicuda/src/drv/tinynv.c:1258`, `:1311`; `libicuda/src/exec/timeline.c:508`). Each wait is bounded; the boot is longer. The "forever" case rests on transport RPC deadlines (A-B H2), not re-checked here. The commit message of `6f78f73` records the lock-held waits as a known remainder: "the lock-held waits in copies, launches and boot are bounded and cannot deadlock, but they stall other threads up to 30 s". That quote predates the unload fix, whose lock is not bounded (see the unload entry under "Found during this check"). The `exec.h` note that commit added was removed by `150762c`. **Added 2026-11-26 (fix/alloc-zero):** `cudaMalloc` on the card now waits under `g_lock` too. It zeroes the new mapping before returning (`libicuda/src/drv/tinynv.c:665` into `tinynv_exec_alloc_zeroed`, `libicuda/src/exec/copy.c:251-274`), and the zero waits for every launch and copy already queued, not only its own copies: the stage claim (`libicuda/src/exec/copy.c:235`, through `:78` and `:82`), the stage drain, a whole-device idle (`libicuda/src/exec/copy.c:238`), and for a mapping larger than the stage a second whole-device idle (`libicuda/src/exec/copy.c:244`). Each wait is up to 30 s (`libicuda/src/exec/timeline.c:506`), plus 30 s for the CE leg of each idle when CE routing is on (`:508`), and the copies' arena laps can wait too (`libicuda/src/exec/batch.c:97-101`). The waits run one after another, so the bound is a sum of them, not 30 s. The common case, one kernel still running 30 s after `cudaMalloc` was called, fails at the drain after 30 s. Local-memory growth waits the same way through the same function (`libicuda/src/exec/launch.c:31`). On a failed zero nothing dirty is handed out and nothing is freed while the engines may still write it. The error, which the shim prints as one `[icudart] cudaMalloc failed:` line, names the wait as the cause and says what becomes of the mapping. The mapping is parked in the exec (`libicuda/src/exec/copy.c:265-268`, 8 slots) and freed by the next zeroed allocation or `cudaFree` that finds the gpu idle (`libicuda/src/exec/copy.c:257`, `libicuda/src/drv/tinynv.c:747`). With all 8 slots taken it is leaked until the process exits, and the error says so (`libicuda/src/exec/copy.c:270`). Before this change a failed zero waited a second time before deciding, and it leaked the mapping silently when that wait failed too. Test: `test_exec_life.c` zerowait (fake exec only). |
| M7 | `tinynv_cubin_global` can return an offset outside the module | **FIXED** | `libicuda/src/exec/cubin.c:206-210`: the parser refuses an object symbol unless `value <= size && sz <= size - value`. `libicuda/src/bringup/image.c:468` repeats that check. `libicuda/src/drv/tinynv.c:551-553` and `libicuda/src/drv/tinynv.c:565-567` bound the answer against the laid-out length before handing out a pointer. `libicuda/src/exec/cubin.c:174-178` refuses an addressed empty section, the one layout that could put an in-section offset past the image. Commits `e17c2d8` (red), `ad04072`, `de355ff`. Test: `test_cubin_malformed.c` (globalwrap, globalnowhere). |

## Open and unverified items

### Findings

- **H5**: fixed on 2026-11-25, after this check. Both remainders were open at the check: a batch staged before a
  failure could be rung through `tinynv_exec_reached`/`_reached_ce`, and with `TINYNV_GRAPH_PACE` the pacing returns
  left `defer_ring` set. See the H5 row (commits `d702b3c` red, `ebce841`; `test_exec_poison.c` staged,
  `test_exec_life.c` pace).
- **H9**: fixed on 2026-11-25, after this check. After a timed-out wait, stage 0 was reused while late work could
  still write or read it. See the H9 row (commits `1f63cc0` red, `7015e62`; `test_exec_life.c` dlstage, zerostage,
  kstage). The verifier of that fix found the same hole under `TINYNV_SYNC`, where a copy's own sync wait timed out
  before its caller marked the stage (commits `dbe78fe` red, `eb16387`; syncdl, synczero, syncup). Verified only on
  the fake exec, not on the card: the arms play the late work with a thread. The card is not needed for the change.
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

- **Module unload runs without `g_lock`: FIXED on 2026-11-25** (open at this check).
  - What happened: `tinynv_module_unload` drained and unmapped without the lock (`libicuda/src/drv/tinynv.c:507-530`
    at `b85ca96`; `module_drained` calls `tinynv_exec_idle` at `libicuda/src/drv/tinynv.c:509`).
  - How it is reached: `__cudaUnregisterFatBinary` (`shim/cudart/cudart.c:297`, unload at `:307`), for example on
    `dlclose`.
  - Consequence: if another thread is between `exi_batch_begin` and its submit (`batch_open > 0`), the unload poisons
    the exec as "a batch was begun and never handed over". Otherwise `flush_chain` races that thread's chain and arena
    state, and the `vmap_free` in `tinynv_exec_unload` runs concurrently with its mm and TLSF calls.
  - Window: on a normal exit the atexit teardown runs first and sets `torn_down`, so the window is an unload in
    mid-run.
  - Origin: macuda is the same (`cuda-shim/libtinynv/src/tinynv.c:592-616` at 4dfe821), so this predates the port. It
    broke the audit's assumption that `g_lock` serialises every exec call except H9's.
  - Fix: `libicuda/src/drv/tinynv.c:519-540` takes `g_lock` (`:522`) before the drain hook and releases it
    (`:533`) after `tinynv_exec_unload`. That covers the reads of `is_loaded`, `torn_down` and `booted`, the drain and
    the unmap. It is not `WITH_LOCK`: after the teardown an unload still frees the module's host memory and returns
    OK. The drain is a top-level wait, so it gives the lock up while it polls, like stream and event sync:
    `module_drained` (`libicuda/src/drv/tinynv.c:510-512`) calls `tinynv_exec_idle_yield`. `is_loaded` and
    `torn_down` are read again after the wait, and the unmap follows in the same hold. A teardown during the wait ends
    it, and the unload is then refused and the module kept. With CE routing the CE leg still holds the lock (M6).
    Commits `86a67b4` (red), `0dcaea3`. Test: `test_null_threads.c` (unload), in `run.sh` and in `make test-tsan`.
    The arm replaces the drain with a hook, so it checks the lock discipline, not the yield.
  - Forked child: the verifier of that fix found that a child forked while another thread held `g_lock` inherits the
    lock held, and its unload (what `__cudaUnregisterFatBinary` does at exit) never returned. In the verifier's
    probe 19 of 20 children hung (20 of 20 in a rerun at `4c2dcc0`); before `0dcaea3`, 20 of 20 returned. Fixed: in
    a process that did not open the device, the unload takes no lock, does not drain and does not unmap; it frees
    only the module's host memory and returns OK
    (`libicuda/src/drv/tinynv.c:521`). The judgment, `foreign` (`libicuda/src/drv/tinynv.c:517`), is the one the exit
    teardown's trampoline makes (`icd_foreign`, `libicuda/src/icd_core.c:113-115`, used at `:384`) when a session is
    open. The null device has no session, so there it compares the pid with the one `tinynv_init` recorded
    (`libicuda/src/drv/tinynv.c:368`). Commits `4c2dcc0` (red), `ab63236`. Test: `test_null_threads.c` (forkunload,
    on the null device and with a test card attached), in `run.sh`; not in `make test-tsan`, because it forks. The
    verifier's probe, relinked against `eb16387`'s library: 20 of 20 children returned.
  - What is guaranteed, and what is not: in the opener, the unload's drain waits on no other thread, and nothing in
    libicuda or shim calls `tinynv_module_unload` with `g_lock` held (`shim/cudart/cudart.c:307`). In a forked child
    the unload does not take the lock (other calls in the child, such as `tinynv_init` at
    `libicuda/src/drv/tinynv.c:365`, still do). On the null device the child is told apart by pid alone, so a
    descendant that later reuses the opener's pid would be taken for the opener; not reproduced. The exit teardown takes the lock with a bounded trylock
    (`libicuda/src/drv/tinynv.c:133`) and drains yielding waiters with a bound (`libicuda/src/drv/tinynv.c:176-187`).
    The unload's own `pthread_mutex_lock` (`libicuda/src/drv/tinynv.c:522`) is not bounded: it waits as long as
    another thread of the opener holds the lock.
  - Remaining risk (inferred from the code, not run): when the teardown gives up after its 35 s trylock
    (`libicuda/src/drv/tinynv.c:134-138`), it returns without setting `torn_down`. An unload later in the same exit,
    for example from `__cudaUnregisterFatBinary` (`shim/cudart/cudart.c:297`, unload at `:307`), then blocks on
    `g_lock` (`libicuda/src/drv/tinynv.c:522`) behind the same holder, so the exit can hang instead of ending after
    35 s.
  - Card: the misnamed poison, the `vmap_free` race and the yielding drain itself need a booted exec, which nothing
    offline provides. The test checks the lock discipline that prevents the first two: on the null device, with a
    hook that does not yield in place of the drain, unloads no longer drain concurrently with each other or with
    launches.
- **An event recorded at value 0 answered complete on a poisoned exec: FIXED 2026-12-01** (commits `9d125a9` red,
  `7560b56`; verified with a test hook on the null device, not on the card). `tinynv_event_query` returned OK with
  `*complete = 1` when the event's `value` and `ce` were both 0 (`libicuda/src/drv/tinynv.c:1253` at `b85ca96`),
  before it reached `tinynv_exec_reached`, which is what refuses on a poisoned exec (H5 row). So a query of such an
  event, recorded on an idle device or never recorded, reported success after the poison. That path read nothing and
  rang no doorbell, so it did not reopen H5's remainder 1. Found in the fresh verification of 2026-11-25.
  - Fixed: on a booted device such an event is first checked by `tinynv_exec_refused`
    (`libicuda/src/exec/timeline.c:184`, which is `exi_refuse`), and a poisoned exec returns `TINYNV_ERR_DRIVER` with
    the poison's cause (`libicuda/src/drv/tinynv.c:1281-1285`). It still reads nothing and rings no doorbell, and on a
    healthy exec it still answers complete.
  - Siblings: `tinynv_event_sync` (through `tinynv_exec_wait`), `tinynv_stream_sync` (through the idle's flush) and
    `tinynv_stream_flush` already refused, and the test now checks them too. The shim has no `cudaStreamQuery`; there
    is no driver-API `cuEventQuery` or `cuStreamQuery`.
  - Not changed: on the copy-engine route `tinynv_stream_wait_event` only records the dependency
    (`libicuda/src/drv/tinynv.c:1326`) and returns OK on a poisoned exec. It is neither a query nor a wait; the next
    launch, copy or sync refuses.
  - Test: `test_shim_api.c` (`poisoned_event`), through `tinynv_test_exec` (`libicuda/src/drv/tinynv.c:413`), which
    marks the device booted with a healthy or poisoned exec and no card behind it.
- **A timed-out wait does not poison** (`libicuda/src/exec/timeline.c:475` at `b85ca96`, `:477` at `eb16387`). Work
  that wait was for may still be running. Where its bookkeeping was then reused, the result was the H9 remainder. That
  is now closed by keeping stage 0 marked pending across a failed drain (H9 row), not by poisoning. The wait itself
  still does not poison, by design.
- **`tinynv_exec_fini` frees without a quiesce.** `libicuda/src/exec/timeline.c:992-1011` still frees every exec DMA
  buffer with no quiesce. No caller in `libicuda/src`, `shim`, `icudad` or `common` uses it today. A future caller
  would reintroduce H4.
