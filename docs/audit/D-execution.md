# Audit: module D (execution and memory management)

Source: macuda `4dfe821` (`cuda-shim/libtinynv`). There is no `cuda-shim` change between `523fe40` (the A-B audit's
commit) and `4dfe821`. Files in scope, under `src/`: `exec.c` (3632 lines), `submit.c`, `qmd.c`, `arena.c`, `tlsf.c`,
`cubin.c`, `gpu.c` and their headers. `image.c` is included too: it implements half of `cubin.h`
(`tinynv_cubin_image`, `tinynv_image_relocate`, `tinynv_cubin_global`), and `tinynv_exec_load` runs it on every module.
Callers in `tinynv.c`, `mmu.c` and `pt.c` were read only where module D's behaviour depends on them.

Audited 2026-11-20 against the checklist in [import-plan.md](../import-plan.md), in the format of
[A-B-transport-teardown.md](A-B-transport-teardown.md). This was a read-only audit: neither repo was modified.

## What was run (evidence)

- **macuda's own offline tests, rebuilt with `-fsanitize=address,undefined -fno-sanitize-recover=undefined`.** They ran
  in a `mktemp` copy of `cuda-shim/libtinynv`, with its `third_party` symlinked to the original. The Makefile's
  isolating environment was set (`TINYNV_SOCKET=`, `TINYNV_EMERGENCY_BM=0`, `TINYNV_WATCHDOG=0`,
  `TINYGPU_APP=/nonexistent/...`, `TINYGPU_SERVER_SCRIPT=/nonexistent/...`, `TINYGPU_SERVER_LOG=/dev/null`), and
  `TMPDIR` pointed at a scratch directory. Every test exited 0 with no sanitizer report:

  | test | result |
  |---|---|
  | test_arena | passed (prints no check count) |
  | test_exec_mode | 170 checks, 0 failed |
  | test_delta | 17100 checks passed |
  | test_qmd_cost 20000 | passed (measurement only) |
  | test_mm, test_mm allocseq-k129.txt | all checks passed (106 mallocs, 1968 launches replayed) |
  | test_tlsf_used | 113 checks passed |
  | test_kernel_attrs | 97 checks passed |
  | test_elf_abi | 12 checks passed |
  | test_module_unload | 9 checks passed |
  | test_upload_order | 27 checks passed |
  | test_ce_route | 163 checks passed |
  | test_num_barriers | all checks passed |
  | test_submit reference-submit.txt | 32 checks passed |
  | test_qmd reference-qmd.txt | all checks passed |
  | test_cubin, on 8 committed fixtures and 3 spike cubins | all checks passed |
  | test_api (sm86 and sm120 vecadd, null device) | all checks passed |
  | test_reloc printf_kernel.sm120.cubin | all checks passed |

  `test_image` was not run: its fixture (`../spike/norm.cubin`, ggml build output) is not shipped, and the Makefile
  skips it in that case. `test_global` and `test_thread_limit` need NVIDIA-built fixtures that are not shipped either.
  The real server pid (`pgrep -f "TinyGPU server"`) was 57296 before and after every run.

- **One probe, outside both repos** (scratchpad `probe_d.c`). It links the sanitizer build of `libtinynv.a` and feeds it
  bytes copied from the committed fixture `test/fixtures/abi8-sm80.cubin` (3112 bytes, allocated at exactly that
  length), with one field patched per case. The results are used as evidence below.

  | case | patch | result |
  |---|---|---|
  | shent | `e_shentsize = 8`, one header at `len - 8` | ASan heap-buffer-overflow READ at `cubin.c:108` |
  | offwrap | `.nv.info.<k>` `sh_offset = 2^64 - 0x20` (`off + size` wraps to 0x1c) | ASan heap-buffer-overflow READ at `cubin.c:144`, 32 bytes before the image |
  | nobits | the same section typed NOBITS, offset 1 MB past the file | ASan BUS at `cubin.c:144` |
  | addrwrap | `.text.<k>` `sh_addr = 2^64 - 0xc0` | parse accepts; ASan heap-buffer-overflow **WRITE of 384 bytes** at `image.c:96`, 192 bytes before the image buffer |
  | relocwrap | a `tinynv_reloc_t` built by hand with `at = 2^64 - 4`, passed straight to `tinynv_image_relocate` (that `addr[t] + r_offset` from the file can produce it is code reading of `image.c:245`) | ASan heap-buffer-overflow **WRITE** at `image.c:264`, 4 bytes before the buffer |
  | tlsf | `tinynv_tlsf_alloc(a, 2^64 - 0x1000, 0x1000)` on a 1 GiB heap | UBSan: negative shift at `tlsf.c:34`; without UBSan it **succeeds** with the whole 1 GiB block |
  | threads | `tinynv_launch` with block (1024, 1024, 4096), then block (0,1,1), then grid (0,1,1) | all three **accepted** (`threads` is 2^32, which wraps to 0) |

  The offwrap case's first attempt used `sh_offset = 2^64 - 0x40`, which does not wrap, and the parser refused it
  correctly ("section 8 is out of range"). The wrap needed `2^64 - 0x20`. The threads case ran on the null device; see
  M2 for what the card path adds.

- Everything else is by code reading, and each finding says which kind of evidence it rests on.

## Counts

| severity | count |
|---|---|
| critical | 0 |
| high | 9 |
| medium | 7 |
| low | 18 |

**The ranking rule** is the one A-B uses: severity is consequence *and* whether today's code reaches it on a realistic
trigger.

- **Critical** means it can panic the Mac or corrupt the card on a trigger in ordinary use (a Ctrl-C, a crash, a kill)
  with today's code and today's server. Nothing in module D met that bar.
- **H3 and H4 have critical consequences** (the engine executing stale command bytes; host DMA freed under a card that
  may still be mastering the bus). They are ranked **high** only because their trigger is latent:
  - today's transport cannot report a failed write;
  - today's server never really unmaps a DMA buffer before the session ends.

  Both triggers arrive with iCuda's rewrite (transport calls that return a status; a dext that really unmaps). Treat
  them as **must fix before import**.
- **H1 and H2** need a crafted or corrupted cubin. Cubins come from the application, and from fatbins inside the
  libraries it links (torch, cuBLASLt). That is not a hostile-input boundary today, but the parser is the one piece of
  module D that reads untrusted bytes, and H1 writes host heap memory with bytes from the file.

---

## High

### H1. A crafted cubin writes host heap memory in the image layout and the relocation pass

- **Where:**
  - `src/image.c:89` (`addr[i] + size` wraps when the image length is computed), `:96` (`memcpy(bytes + addr[i], ...)`);
  - `:122-125` (the same for a NOBITS section with a declared address);
  - `:263-264` and `:269-270` (`r->at + 8 > im->len` wraps; `r->at = addr[t] + r_offset`, built at `:245` from the
    file);
  - `:67` (`grow` doubles `cap2` with no overflow check: a want above 2^63 loops forever);
  - `:316` in `tinynv_cubin_global` (`value + sz > s->size` wraps; see M7).
- **What happens:** `sh_addr`, `r_offset` and the symbol values are taken from the file and added with no overflow
  check.
  A section whose `sh_addr + sh_size` wraps makes `place` compute a small image length and then `memcpy` the section to
  `bytes + sh_addr`, which is before the buffer. A relocation whose target offset wraps passes the length check and
  `wr64`/`wr32` writes before the buffer. Both run inside `tinynv_exec_load` (`exec.c:2451`, `:2461`), on the first
  launch of every kernel, and in `tinynv.c:650`.
- **Evidence:** probe cases addrwrap (WRITE of 384 bytes, 192 bytes before the 4096-byte image buffer, contents from
  the file) and relocwrap (WRITE 4 bytes before the buffer, value `image_va + target + addend`, where `target` and
  `addend` come from the file). The relocwrap probe fed `tinynv_image_relocate` a hand-built record; that the file can
  produce it rests on reading `image.c:245`, where `at = addr[t] + r_offset` with `r_offset` read straight from the
  RELA entry and never checked against section `t`'s size.
- **Decision: rewrite** together with `cubin.c` (H2). One bounds-checked reader with `add_overflow`-style helpers for
  every offset/size/address, a whole-image upper bound (for example 256 MB) checked before any allocation, and
  relocation targets checked against their own section's size, not just the image length.

### H2. The cubin parser reads out of bounds on a crafted section table

- **Where:** `src/cubin.c`:
  - `:105` checks `shoff + shent * shnum > len` but never that `e_shentsize >= 0x40`, while `:108-113` read 0x40 bytes
    of every header and 0x28 bytes of the string-table header. The sum can also wrap for a huge `shoff`;
  - `:116` checks `off + size > len`, which wraps, and exempts NOBITS (type 8) entirely;
  - but `:143-144` (`.nv.info.<k>`), `:155` (`.nv.info`), `:169` (the symbol table) and `:193-196`
    (`.note.nv.cuinfo`, `.nv.cuver`) read `img + sec.off` on a section of any type;
  - `:31` (`str_at`): `tab_off + tab_size > len` wraps the same way.
- **What happens:** the parser walks memory before or past the image. Under ASan this is a report; in a release build
  it is a SIGSEGV or SIGBUS in the application, which then runs the crash teardown that A-B's C1 already covers.
  `tinynv_cubin_parse` runs at module load (`tinynv.c:578`), before any kernel is used.
- **Evidence:** probe cases shent (READ at `cubin.c:108`), offwrap (READ 32 bytes before the image at `:144`) and nobits
  (BUS at `:144`).
- **Decision: rewrite** with H1. Refuse `e_shentsize < 0x40`; compute every bound as `off <= len && size <= len - off`;
  require PROGBITS (or the expected type) for every section whose bytes are read; check the string table the same way.
  The fuzz plan below targets exactly this.

### H3. Submission assumes transport writes always land: stale arena bytes can be executed

- **Where:**
  - `src/exec.c:948-965` (`push_shadow`: `nv_wr_block` of the command and descriptor shadow returns void);
  - `src/exec.c:1289-1306` (`submit_batch` stages and rings straight after `push_shadow`, with nothing to check);
  - `src/submit.c:312-331` (`tinynv_submit_stage`: the ring entry `nv_wr_block` at `:326` and GP_PUT `nv_wr32` at
    `:328` return void);
  - `src/submit.c:378-395` (the fence read before the doorbell: a mismatch that is not all-ones, on a gpu not marked
    lost, prints a warning for the first four times and then **rings anyway**);
  - `src/submit.c:406` (the doorbell, `tinynv_wr32`, void).
- **What happens:** arena segments are recycled (`arena()`, `exec.c:967-1081`), so a command-buffer address always
  holds the bytes of some earlier batch. If the shadow write fails or lands partially and the ring entry and doorbell
  still go out, the engine fetches the earlier batch's methods: old QMDs, old semaphore releases, old copy addresses
  that may now belong to other allocations. That is silent card-side corruption, or a fault that ends the channel. The
  only guard today is `g->lost` (and all-ones on the fence read), which catches a dead server but not a single failed
  or timed-out write.
- **Why it is latent:** today's TinyGPU writes cannot fail short of the connection dying. iCuda's transport returns a
  status and has deadlines, so a write can time out while the session survives. That is exactly the case this code
  cannot see.
- **Evidence:** code reading.
- **Decision: fix** while porting to the new transport. Every write on the submit path returns a status; a failed
  shadow push must stop the batch before `tinynv_submit_stage`; a failed stage must not ring; a fence mismatch must
  fail the submit, not warn. Any failure here sets the sticky poisoned state from H5.

### H4. Teardown frees host DMA memory before bus mastering is confirmed off

- **Where:**
  - `src/tinynv.c:167-190` (`put_the_card_down`): `tinynv_exec_idle`, then `tinynv_exec_fini` (`:187`), which runs
    **even when the drain failed** unless `TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL=1`, then `tinynv_gpu_close` (`:190`);
  - `src/exec.c:3400-3632` (`tinynv_exec_fini` frees the semaphore page, the stage buffer, the graph mirror, both arena
    regions, the CE command buffer, the keep-alive ring and its flag);
  - `src/gpu.c:145-166` (`tinynv_gpu_close`: `tinynv_dev_quiesce` returns void, and `gsp_fini`/`flcn_fini` free the
    GSP queues whether or not the quiesce took effect).
- **What happens:** after a drain timeout the card may still be running work that writes the semaphore page, the stage
  buffer or the GSP queues. `exec_fini` frees those before the quiesce has even been attempted, and `gpu_close` frees
  the rest after a quiesce nobody confirmed. With a backend that really unmaps, a card still mastering the bus then
  writes through a translation that was just destroyed. That is the DART fault macOS latches until the card is
  re-enumerated (the comment at `gpu.c:146-149` describes exactly this shape), a critical consequence under the
  ranking rule.
- **Why it is latent:** TinyGPU's wire protocol has no UNMAP_SYSMEM. `tg_dma_free` frees only the client's page list,
  and the server keeps the pages until the session ends. The order is DART-safe today by accident of the backend.
- **Evidence:** code reading of the three functions and of the server's DMA free path.
- **Decision: fix.** The rule to carry into iCuda: no host DMA buffer is freed until bus mastering is confirmed off
  (by a status-returning quiesce plus a read-back of PCI_COMMAND), or until the work that targets it has been
  confirmed complete. On a failed drain, leak the buffers and let the dext reclaim them at session end. Move every DMA
  free in `exec_fini` behind the quiesce.

### H5. A failure in the middle of a flush leaves a stuck flag, drops launches, and nothing marks the context poisoned

- **Where:** `src/exec.c`:
  - `:1492` (`nchain = 0` before anything that can fail);
  - `:1560` sets `in_chain_flush = 1`, and only `:1857` clears it. Nine `return -1` exits lie between them (`:1763`
    the descriptor copy, `:1793` `batch_begin`, `:1806` an inline upload, `:1822`, `:1827`, `:1828`, `:1829` command
    building, `:1847` and `:1852` the profile releases), and every one leaves it set;
  - `:1757-1763`: the descriptor copy runs with `defer_ring = 1`, so a failure after it was staged leaves a ring entry
    staged but not rung; the next submit's doorbell announces it;
  - `:1329` (with the flag stuck, **every** later compute submit fails);
  - `:1154` (with the flag stuck, copy batches on the copy queue **skip their CE acquires**);
  - `:1213` (`ce_acq[qi]` is committed in `batch_begin`, before the batch it describes is submitted).
- **What happens:** one transient failure (a 30 s arena segment wait, a transport error, an inline upload refused)
  ends the flush with the chain already forgotten. The application sees one failed call, but its launches are gone and
  later calls report errors that have nothing to do with them. Worse, a copy batch that skips its acquire can overwrite
  a buffer that compute work is still reading: silent wrong results. `ce_acq` claims an acquire the engine never saw,
  so the next batch can skip a wait it needed. There is no sticky "exec poisoned" state anywhere in module D, so
  nothing stops later work from running on top of a half-applied state.
- **Evidence:** code reading.
- **Decision: fix.** Add one sticky `ex->poisoned` set on any failure after the first byte of a batch is staged; every
  entry point refuses with a clear error while it is set, and only a full drain plus reset clears it. Commit
  `nchain = 0`, `ce_acq` and `in_chain_flush = 0` only after the submit succeeds (or clear them on every exit with a
  single cleanup label).

### H6. Graph teardown frees or recycles recording memory while work that reads it may be in flight

- **Where:** `src/exec.c`:
  - `:1912` (`tinynv_exec_graph_free` idles only when `r->sealed && r->launches`, and ignores the result of
    `tinynv_exec_idle`);
  - `:1913-1924` (the memory then goes back to the graph pool or to `tinynv_vmap_free`);
  - `:2007` (`graph_end`: a failed `tinynv_exec_copy` of the recording, which may have submitted some of its chunks,
    calls `graph_free` before `:2008` sets `sealed`, so no idle runs);
  - `:2011` (a failed first `graph_launch` also calls `graph_free`. The recording is sealed, but `r->launches` is
    incremented only on success (`:1986`), so it is still 0 and again no idle runs. The chains already submitted by the
    loop at `:1945-1981`, or staged under `defer_ring` and announced by the next doorbell, still read `r->mem`);
  - a failed later replay has `launches > 0`, so the idle does run there, but its result is ignored.
- **What happens:** the copy engine or a chain is still reading `r->mem` when it goes back to the pool (the next
  recording overwrites it while it is being read) or to `vmap_free` (the VA is reused by a `cudaMalloc`, so the engine
  reads or writes another allocation). An idle that timed out is treated as success, with the same result.
- **Evidence:** code reading.
- **Decision: fix.** Free graph memory only after a successful wait on the timeline value of the last submission that
  referenced it (record that value in the recording). On a failed wait, leak and poison (H5).

### H7. Growing local memory commits the new size before allocating, and can leave the engine pointing at freed memory

- **Where:** `src/exec.c:2421-2442` (`tinynv_exec_ensure_local_memory`):
  - `:2423` sets `ex->slm_per_thread` before `tinynv_mm_alloc_buffer` (`:2431`) can fail;
  - `:2433-2435` idles, frees the old SLM and installs the new one, then `:2439-2441` builds and submits the batch that
    tells the engine where the new SLM is. If `batch_begin`, `tinynv_cmd_local_memory` or `run` fails, the engine's
    local-memory window still points at the **freed** old range;
  - `:2423` `(per_thread + 31)` and `:2613` `k->min_stack + 0x240` wrap for a crafted `min_stack`.
- **What happens:** after an allocation failure, a later kernel whose stack is between the old and new size gets
  `per_thread <= slm_per_thread`, so no growth, and runs with too little local memory: stack spills land in another
  thread's slice or past the range. After a submit failure, every later kernel uses the freed VA as its stack. When
  that VA is reused, kernels silently corrupt someone else's buffer.
- **Evidence:** code reading.
- **Decision: fix.** Commit `slm_per_thread` and free the old range only after the configuration batch has completed
  (or at least been accepted); on any failure keep the old range mapped and poison.

### H8. A failed module load unmaps the image with no idle, and uploads queued for it still go out later

- **Where:** `src/exec.c:2461-2467` (`tinynv_exec_load`: a failure in relocate, upload or zero calls
  `tinynv_exec_unload`, which is `vmap_free` with no idle; `tinynv_exec_unload` at `:2483`).
- **What happens:** `tinynv_exec_upload` and `tinynv_exec_zero` may already have queued work aimed at
  `out->mem.va`: a copy batch, or an inline upload held in `inline_pend` to ride the next compute batch. The VA is
  freed immediately. The held inline upload is emitted later into whatever owns that VA by then (a `cudaMalloc`,
  another module's image).
- **Evidence:** code reading.
- **Decision: fix.** On the failure path, drop every `inline_pend` entry whose target lies in the image range, and wait
  for any submitted upload before `vmap_free` (or leak the range and poison).

### H9. The download-by-kernel path races other threads on the shared stage buffer

- **Where:** `src/tinynv.c:829-861` (`download_by_kernel`, module E, built on module D's stage):
  - `:851` claims the stage, the launch runs, and `:858` idles, each under a **separate** acquisition of `g_lock`;
  - `:853` and `:856` call `tinynv_exec_set_internal` with no lock at all;
  - the `memcpy` out of the stage host buffer (`:860`) runs after the lock is released;
  - the kernel's write into stage slot 0 is not recorded in the stage bookkeeping (`stage_pend`).
- **What happens:** llama.cpp calls the driver from several threads. Between `:851` and `:860`, another thread's
  `cudaMemcpy` host-to-device can claim the same stage slot and overwrite it, so the first thread copies out the
  second thread's bytes: silent wrong data. The unlocked `set_internal` flips a flag that another thread's launch reads
  under the lock, so a user launch can be classified as internal (or the reverse).
- **Evidence:** code reading.
- **Decision: fix** (in module E's port, but the stage API in D should make it hard to misuse): hold the lock from
  claim to `memcpy`, or give the download its own stage slot recorded in `stage_pend`; take `set_internal` under the
  lock or pass it as a parameter of the launch.

---

## Medium

- **M1. Size overflow in the allocation path hands out small allocations.**
  - `tlsf.c:126` (`req_size + align - 1`) and `:131` (`round_up`) wrap; `:34` then shifts by a negative amount.
  - `mmu.c:161` (`tinynv_mm_alloc_va`: `round_up(size, PAGE)` wraps to 0, so a 16-byte block is allocated), reached
    from `pt.c:490` and `:571`; `mmu.c:67` (physical allocation) rounds the same way.
  - `tinynv.c:737` (`n + slack_kb * 1024` is not checked).
  - Scenario: an application size computation that overflows (CUDA would answer out of memory) gets a successful
    `cudaMalloc` backed by a zero-page or small mapping, and its kernels then write over neighbouring allocations or
    fault. Probe tlsf: a request of 2^64 - 4096 returned the whole 1 GiB heap.
  - **Fix:** refuse a request where any of these sums overflows, at the API boundary and again in `tlsf_alloc`.
- **M2. Launch geometry is not validated.** `tinynv.c:1386`: `threads = bx * by * bz` is an unsigned product, so
  (1024, 1024, 4096) wraps to 0 and passes the `threads > bound` check. Zero block or grid dimensions are not refused.
  Probe threads (null device): all three launches were accepted. On the card path, `tinynv_qmd_set` (`qmd.c:79-98`)
  refuses a value wider than its field, and the block fields are 16, 16 and 8 bits (`nv_regs.h:636-641`), so z = 4096
  would be refused there. But (32768, 32768, 4) fits every field and its product also wraps to 0, and a zero dimension
  fits too (code reading). What the card does with either was not determined (likely a channel error, then the 30 s
  wait). **Fix:** 64-bit product, refuse zero and anything over the bound, as CUDA does.
- **M3. Shared memory size wraps.** `exec.c:2510`: `(uint32_t)(0x400 + static_smem + dyn_smem + 127)` wraps for a
  `dyn_smem` near 2^32, and the small result passes `qmd.c:169-175`'s ceiling. The kernel then indexes shared memory
  past what the QMD reserved: a hardware exception and a dead channel, or another CTA's shared memory. **Fix:** compute
  in 64 bits and refuse above `TINYNV_SMEM_MAX_PER_BLOCK`.
- **M4. Constant bank 0 geometry is taken from the cubin without checking it against the slot.**
  - `exec.c:2532`: `constbuf_size[0]` is the cubin's section size, not the `cbuf0_bytes` actually allocated in the
    arena (`param_base + params_len`), so the kernel may read past its slot into the next launch's parameters.
  - `cubin.c:61-68`: KPARAM_INFO offsets and sizes, and the PARAM_CBANK `param_base`, are never checked against
    `param_size` or the bank size. The `memcpy` at `exec.c:2729` stays inside the slot (`tinynv.c:1380` bounds
    `params_len`), so this is wrong arguments, not a host overflow.
  - **Fix:** clamp `constbuf_size[0]` to the slot; refuse a cubin whose parameter table does not fit its bank.
- **M5. The GPFIFO ring has no capacity check.** `submit.c:312-331` increments `q->put` and writes slot
  `put % entries` without comparing it to the consumer (GP_GET reads 0 on this backend). The rings have 0x10000 entries
  (`gsp.c:1438-1449`). Anything that stages more than that ahead of the engine overwrites an entry not yet fetched, and
  the engine runs the wrong batch. Today the timeline waits keep the backlog far below that, but nothing enforces it.
  **Fix:** track the completed timeline value per ring entry and wait (bounded) before reusing a slot.
- **M6. `g_lock` is held across waits of up to 30 s, and teardown waits of 30 s + 30 s.** `WITH_LOCK`/`WITH_STREAM` in
  `tinynv.c` wrap `tinynv_exec_wait`, the arena segment wait (`exec.c:967-1081`) and graph pacing. Every other
  application thread blocks for that long, and with A-B's H2 (transport RPCs with no deadline) it can be forever.
  **Fix:** with the new transport, give every RPC a deadline shorter than the lock hold the caller can tolerate, and
  wait on the timeline without the global lock where the state allows.
- **M7. `tinynv_cubin_global` can return an offset outside the module.** `image.c:316`: `value + sz > s->size` wraps,
  so a crafted symbol yields an `image_off` far past the image. `tinynv.c:626` adds it to the image VA and hands it to
  the application as a device pointer; a `cudaMemcpyToSymbol` then writes into another allocation. **Fix:** fold into
  the H1 rewrite (`value <= size && sz <= size - value`).

## Low

| # | where | what |
|---|---|---|
| L1 | `cubin.c:107`, `:123`; `tlsf.c:90` | `calloc` results are used unchecked: a null dereference on out-of-memory. |
| L2 | `cubin.c:70` | the MAX_THREADS product of three u32 values can wrap, giving a bound of 0 or a small number. |
| L3 | `cubin.c:142` | `static_smem = (uint32_t)sec.size` truncates a section over 4 GB (then M3). |
| L4 | `cubin.c` kernel table | duplicate kernel names are accepted and the first one wins silently. |
| L5 | `cubin.c:153-179` and kernel matching | O(kernels x sections): about 8012 x 32k `strcmp` calls on a ggml cubin; a slow load, a DoS on a crafted one. |
| L6 | `tlsf.c:140` | alignment is applied relative to the heap base, not absolute; correct only while every base is aligned to the largest alignment a caller asks for (not established for every caller). |
| L7 | `arena.c:18-19` | `(next + align - 1) & ~(align - 1)` assumes a power of two; `off + bytes > size` can wrap. All callers pass constants and small sizes today. |
| L8 | `exec.c:1380-1407` | `run()` sets `ex->reserved` before `submit_batch` can fail; the waits clamp to `q_last`, so it is cosmetic today. |
| L9 | `submit.c:31-47`, `:64-83` | a failed `push` or an oversize inline upload leaves a partial method header in the cmdbuf; the batch is abandoned on that path, so nothing reaches the engine. The 13-bit NV_METHOD count is not checked for n >= 8192 (callers stay below it). |
| L10 | `submit.c:286` | `ring_entry` shifts the dword count to bit 42 with no field-width check. |
| L11 | `qmd.c:152-153`, many sites in `exec.c` | `getenv`/`strtoull` on every launch: a cost, and `getenv` racing a `setenv` on another thread is undefined behaviour. Read knobs once at init. |
| L12 | `exec.c:1937`; `submit.c:79` | `tails[128]` QMDs (128 x 384 = 48 KB) and `words[TINYNV_INLINE_MAX / 4]` (32 KB) on the stack; fine on the main thread, a real share of a 512 KB secondary thread's stack. |
| L13 | `gpu.c:65`; postmortem in `exec.c` | `atoi` on environment knobs: no error on garbage. |
| L14 | `exec.c:2483` | `tinynv_exec_unload` does no idle; correctness rests on the caller (`tinynv.c` module_unload refuses on a failed drain, which is right). |
| L15 | `exec.c` kernel profile | profile keys can be reused after a module unload, mixing two kernels' numbers. |
| L16 | `pt.c:545-571` | `tinynv_mm_alloc_buffer`'s host path leaks the DMA mapping when the VA allocation fails; a slot leak toward MAX_DMA (module C). |
| L17 | `cubin.c` | the parsed cubin keeps `img` by pointer; its lifetime belongs to the caller and is not documented in `cubin.h`. |
| L18 | `exec.c:1371` | the `TINYNV_DUMP_CMD` debug file is opened without CLOEXEC, so it leaks into any child the application spawns (the bmclear helper, the server script). |

## Bounded waits

Every wait in module D has a deadline: `tinynv_exec_wait` (`exec.c:562-917`), `ce_wait` (`:171-194`) and graph pacing
(`:1951-1960`) are bounded by a deadline plus a 250 ms `tinynv_gpu_probe`; the arena segment wait is 30 s; the
teardown idle is 30 s + 30 s; `gpu.c:125-126` is a bounded 5 s busy-wait. The only unbounded waits are the transport
RPCs underneath them (A-B H2), so the bound holds only once the transport has deadlines.

## Where module D assumes the transport cannot fail

The whole register and BAR interface D is built on returns void or a bare value: `nv_wr32`, `nv_wr_block`,
`nv_rd32`, `nv_rd_block`, `nv_rd32_send`/`nv_rd32_recv` (`include/tinynv_pci.h:75-106`) and the backend's `quiesce`
(`:61`). A DMA buffer's view points straight at host memory (`tinynv_dma_bind_host`, `:110-112`), so reads and writes
through `sem.dma.view`, `kring.dma.view` and `ka_flag.dma.view` never touch the transport (the keep-alive flag writes
at `exec.c:2819` and `:2830` are of this kind). The sites that do go over the transport:

| site | call | what a failed or timed-out call does today |
|---|---|---|
| `exec.c:960` (`push_shadow`) | `nv_wr_block` to the arena in VRAM | nothing notices; the batch is staged and rung (H3) |
| `submit.c:326`, `:328` (`tinynv_submit_stage`) | ring entry and GP_PUT writes | nothing notices; the doorbell follows (H3) |
| `submit.c:362`, `:373` | the fence read before the doorbell | all-ones latches loss; any other mismatch warns and rings (H3) |
| `submit.c:406` | doorbell, `tinynv_wr32` | nothing notices; the wait then times out after 30 s |
| `submit.c:297-298`, `:308` | GP_GET/GP_PUT and ring entry reads (diagnostics) | a wrong value in a report |
| `exec.c:458` (`rd_desc_region`), `:898` (postmortem) | VRAM reads | a wrong value in a report or postmortem |
| `exec.c:180`, `:780`, `:1957` | `tinynv_gpu_probe` in every wait | the probe is the waits' health check, so its status is checked: these are fine |
| `gpu.c:125-127` (`tinynv_gpu_unload`) | RISC-V CPUCTL and WPR2 reads | the 5 s loop ends on its clock; a failed read looks like "not halted" |
| `gpu.c:161` | `tinynv_gpu_unload` returns a status | **ignored** by `tinynv_gpu_close` |
| `gpu.c:162` | `tinynv_dev_quiesce` | void: the frees after it proceed whatever happened (H4) |

How this list was made:
`grep -nE '\b(nv_wr32|nv_wr_block|tinynv_wr32|nv_rd32|nv_rd32_send|nv_rd32_recv|tinynv_rd32|nv_rd_block|tinynv_dev_quiesce|tinynv_gpu_probe|tinynv_gpu_unload)\('`
over the eight files. It cannot see transport calls made inside functions D calls in other modules (`mmu.c`, `pt.c`,
`gsp.c`, `tinynv_vmap_free`'s invalidate), which belong to those modules' audits. `tinynv_vmap_free` already fails
closed: it leaks the mapping and marks the allocator wedged when the invalidate fails.

## Checklist from import-plan.md

| checklist item | module D |
|---|---|
| Every length, offset and count from outside is validated, overflow-safe | **No.** Files: H1, H2, M7, M4. Application: M1, M2, M3. Card: GP_GET is not used (M5). |
| Error paths fail closed and release in the right order; DMA never outlives bus mastering's owner | **No.** H3, H4, H5, H6, H7, H8. `tinynv_vmap_free` and module unload on a failed drain do fail closed. |
| Nothing unsafe in signal handlers | D installs no handler. But `tinynv_exec_idle`, `tinynv_exec_fini` and `tinynv_gpu_close` are called from the crash handler through `put_the_card_down`, and they use `free`, `fprintf` and `getenv`. That path is A-B's C1 and is not re-ranked here. |
| Threads: shared state locked or atomic; no lock held across a blocking call to the card | **No.** H9 (stage, `set_internal`); M6 (`g_lock` across waits of up to 30 s). D has no lock of its own. |
| File descriptors | One site: `exec.c:1371` (`dump_cmd_maybe`) opens `TINYNV_DUMP_CMD` with `fopen(path, "ab")`, without `"e"`, so the descriptor is not CLOEXEC and stays open for the process's life. It is a debug knob, off by default; listed as L18. Nothing else in the eight files opens a file, socket or pipe (`grep -nE '\b(open|socket|pipe|fopen|dup2?)\('`, comments excluded). |
| No undefined behaviour | **No.** `tlsf.c:34` negative shift and `image.c:96`/`:264` pointer overflow (UBSan, probe). `nv_rd_block`/`nv_wr_block` cast a byte buffer to `uint32_t *`, which is fine for the aligned buffers D passes. |
| A wedged or lost card cannot hang a process forever | D's own waits are all bounded (next section). The transport RPCs under them are not (A-B H2). |

## Checklist coverage per file

| file | overflow-safe parsing | app-controlled QMD/pushbuffer | allocator correctness | DMA lifetime vs in-flight work | unbounded waits | thread safety | void-transport assumption |
|---|---|---|---|---|---|---|---|
| cubin.c | H2, L2, L3 | M4 (KPARAM, param_base) | L1 | n/a | n/a | pure function, no globals | n/a |
| image.c | H1, M7 | relocation values reach the image | `grow` overflow (H1) | n/a | n/a | pure function | n/a |
| qmd.c | widths fail closed (`:79-98`) | M2, M3 checked here and missed | n/a | n/a | n/a | L11 (getenv) | n/a |
| submit.c | L9, L10 | M5 | n/a | n/a | none | under `g_lock` only | H3 |
| arena.c | L7 | n/a | correct rewind preconditions; L7 | segments reused after `seg_value` passes | 30 s, bounded | under `g_lock` | n/a |
| tlsf.c | M1 | n/a | M1, L6; double free refused (`:159`) | n/a | n/a | no lock; callers hold `g_lock` | n/a |
| gpu.c | n/a | n/a | n/a | H4 | 5 s, bounded | init/close only | H4 (quiesce is void) |
| exec.c | H7 (`min_stack`), M3 | M3, M4, M2 (via caller) | H6, H7, H8 | H4, H6, H7, H8 | all bounded | H9 (stage), M6 | H3 |

## Per-file verdicts

| file | verdict | reason |
|---|---|---|
| cubin.c | **rewrite** | every bound is a wrapping sum, section types are not checked before reading, and it shares H1's arithmetic with image.c. |
| image.c | **rewrite** (with cubin.c) | host heap writes from file-controlled addresses (H1); small enough to redo with checked helpers. |
| tlsf.c | **keep, fix** | the algorithm and the double-free refusal are sound; add overflow refusal and absolute alignment. |
| arena.c | **keep, fix** | correct and well tested; make `place` overflow-safe and assert power-of-two alignment. |
| qmd.c | **keep** | field writes check width and fail closed; move the per-launch `getenv` out. |
| submit.c | **fix** | status returns on every write, fail the submit on a fence mismatch, ring capacity, roll back a partial method. |
| gpu.c | **fix** | gate every free on a confirmed quiesce (H4); otherwise small and correct. |
| exec.c | **rewrite the error and lifetime paths, and split** | the happy path is well tested; the failure paths (H5-H8) and the void transport (H3) need a single poisoned state and "free only after the timeline passes" rules that cut across the whole file. |

### Splitting exec.c

Yes. 3632 lines with a dozen subsystems in one translation unit is why the failure paths could not be reviewed
locally. Split along the state each part owns:

1. **timeline.c**: semaphores, `q_last`/`reserved`/`timeline`, `tinynv_exec_wait`, `ce_wait`, idle, and the poisoned
   state. Everything else asks this file "has value V passed".
2. **batch.c**: the arena regions, `arena()`, `batch_begin`, `submit_batch`, `run`, `push_shadow`. The only file that
   stages or rings.
3. **flush.c**: chained QMDs, `tinynv_exec_flush`, delta delivery, `inline_pend`.
4. **copy.c**: copy, upload, download, zero, the stage buffer, and the CE_ROUTE channel.
5. **graph.c**: graph recording, sealing, launch, pacing, free, and the pool.
6. **launch.c**: `build_qmd`, `rec_launch`, `run_inner`, local memory, module load and unload.
7. **diag.c**: profile, kprof, refill instrumentation, postmortem, keep-alive, and every environment knob, read once
   at init into a struct.

`exec.h` keeps the public API; the shared struct goes in a private header.

## Fuzz plan

All harnesses are libFuzzer (`clang -fsanitize=fuzzer,address,undefined`), built offline against the library with no
transport linked, so nothing can reach a card or the real socket.

1. **`fuzz_cubin`** (first, and the one that matters most): input bytes go to `tinynv_cubin_parse`; on success, for
   each kernel (capped at 16) run `tinynv_cubin_image(.., 1, ..)`, then `tinynv_image_relocate(&im, 0x7f0000000000)`,
   then `tinynv_cubin_global` on each STT_OBJECT symbol name. Seed corpus: the 8 committed fixtures in `test/fixtures`,
   the 4 spike cubins, and the probe's 4 patched images (shent, offwrap, nobits, addrwrap). Use an ELF dictionary
   (section names `.text.`, `.nv.info`,
   `.nv.constant0`, `.rela`, `.symtab`; magic `\x7fELF`). Copy the input into an exact-length allocation so ASan sees
   reads past the end. Must reproduce H1, H2 and M7 within minutes before the rewrite, and run clean for 24 h after it.
2. **`fuzz_kernel_name`**: `tinynv_kernel_short_name` on arbitrary byte strings (it parses mangled names from the cubin).
3. **`fuzz_delta`**: `tinynv_delta_runs` on two random buffers of random, equal lengths.
4. **`fuzz_qmd`**: random `tinynv_qmd_program_t` fields through `tinynv_qmd_set`/program, checking that every refused
   value is refused and every accepted value reads back from the descriptor unchanged.
5. **`fuzz_tlsf`**: a random sequence of alloc (size, align)/release on a small heap, checked against a reference model
   (an interval set): no overlap, every block within the heap, `used` equal to the sum of live blocks, a double free
   refused.
6. **`fuzz_arena`**: random place/enter/mark/rewind sequences on one region, checked against a model of which segments
   are still owned by unfinished batches.

## Test gaps

Named tests that do not exist and should, before or with the import:

- `test_cubin_malformed`: the probe's shent, offwrap and nobits cases as regression tests (expect a refusal, not a crash).
- `test_image_wrap`: addrwrap, relocwrap and a wrapping `cubin_global` symbol (expect a refusal).
- `test_tlsf_overflow`: `alloc(2^64 - 4096)`, `alloc(size, 2^63)`, and a request that only overflows after rounding.
- `test_malloc_overflow`: `tinynv_malloc(SIZE_MAX)` and `SIZE_MAX - 4096` on the null device (expect out of memory).
- `test_launch_geometry`: block (1024, 1024, 4096), zero block, zero grid, and `dyn_smem = 0xffffff00` (expect refusals).
- `test_flush_failure`: inject a failure at each `return -1` inside `tinynv_exec_flush` (a fake transport or a fault
  hook) and check that the context is poisoned, `in_chain_flush` is clear and no copy batch skips its acquire.
- `test_graph_free_inflight`: a failing copy in `graph_end` and a failing first `graph_launch`; check that no memory is
  returned before the timeline passes.
- `test_slm_grow_failure`: allocation failure and submit failure in `ensure_local_memory`; check that the old range
  stays mapped and the size is not committed.
- `test_load_failure_inline_pend`: a module load that fails after an inline upload is queued; check that the entry is
  dropped.
- `test_stage_threads`: two threads, one doing download-by-kernel and one doing small `htod` copies, comparing the
  bytes each one gets back.
- `test_submit_write_failure`: a transport stand-in whose write fails once; check that nothing is staged or rung after
  it and that the fence mismatch fails the submit.
- `test_teardown_dma_order`: a fake backend that records frees and the quiesce; check that no DMA free happens before
  a confirmed quiesce, including after a failed drain.
- `test_ring_capacity`: stage more entries than the ring holds without completion; expect a bounded wait or a refusal.

## Assumptions

- The threat model treats the application as trusted with its own memory, but treats cubins as data that may be
  corrupted or crafted (they also come from third-party fatbins). A finding that only lets an application hurt its own
  buffers is ranked medium; one that crashes the driver or writes host memory from file bytes is ranked high.
- The DART-safety of today's teardown rests on TinyGPU having no UNMAP_SYSMEM (`tg_dma_free` frees only the client's
  page list). This was established in the A-B audit's reading of `server.c`, not re-read here.
- `g_lock` in `tinynv.c` serialises every exec call except the ones H9 names. Module D has no locking of its own and
  assumes that.
- The probe ran against the sanitizer build of the library with patched copies of committed fixtures. It never opened
  a device: the threads case ran on the null device, which applies the same launch validation (`tinynv.c:1378-1398`)
  before it branches on `has_pci`.
- GP_GET reading 0 on this backend is taken from comments and code in `submit.c`, not measured here.

## Needs a human security review

- **The shared GPU VA space.** Application kernels and copies run in the same GPU address space as the driver's ring,
  arena, semaphore page and stage buffer. A buggy or hostile kernel can rewrite the driver's pushbuffers or
  semaphores. Whether a corrupted pushbuffer can reach physical-mode copy-engine DMA (and so DART faults on host
  addresses the driver never mapped) was not determined. This decides whether iCuda needs a separate address space or
  a privileged channel for driver-owned memory.
- **The DMA free rule (H4)** for iCuda's dext: whether bus mastering off plus a PCI_COMMAND read-back is a sufficient
  condition to unmap, or whether the dext must also wait for an FLR or a GSP acknowledgement.
- **The exec.c rewrite and split.** The split changes the unit every later audit and test works against; it should be
  agreed before porting begins, not after.
