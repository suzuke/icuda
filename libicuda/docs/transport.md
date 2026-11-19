# libicuda transport (phase 1a step 2b)

What `include/icuda_pci.h` promises, and what the rest of macuda's libtinynv (523fe40, `cuda-shim/libtinynv/src`)
has to change when it is imported onto it. The audit this answers is `docs/audit/A-B-transport-teardown.md`, and the
design decisions it cites are in `docs/design.zh-TW.md`.

## The contract in six lines

1. **Each BAR window is either a mapped pointer or RPC.** `icd_bar_t.ptr` is set when the window is mapped, and the
   access helpers (`icd_rd`, `icd_wr`, `icd_rd32`, `icd_wr32`) then go through memory. When it is NULL they call the
   window's `ops`. The caller writes the same code either way.
2. **Every op returns a status, is bounds-checked and has a deadline.** A status is one of:
   - `ICD_OK`;
   - `ICD_REFUSED` (the server said no; the session carries on);
   - `ICD_ELOST`;
   - `ICD_EINVAL`;
   - `ICD_EFORK`;
   - `ICD_EFULL`;
   - `ICD_EBUSY`.

   An access outside its window or misaligned in it (device windows start on 4 bytes, because server.c's word copy
   faults otherwise) **latches MISUSE and sends nothing**. So does a second thread inside the transport. A deadline that
   passes latches LOST: `ICD_TIMEOUT_DEFAULT_MS`, or `ICUDA_TIMEOUT_MS`, plus 50 ms per MB of bulk.
3. **The loss latch is sticky.** The first cause is kept (`icd_state`). After it, every op fails at once without
   touching the session, and a failed read fills its buffer with all ones. At the latch the session is shut down, so its
   owner (icudad) sees it end and clears bus mastering without waiting for this process (decided 2).
4. **Ordering is explicit.** `icd_wmb` orders this CPU's stores to mapped device memory (`dmb oshst` on arm64). It
   costs nothing on RPC, because the socket orders. `icd_fence` is a round trip: once it returns, every earlier posted
   write has landed.
5. **Split reads are tokens.** `icd_rd_issue` and `icd_rd_take` work per token. A token outstanding on one window does
   not block a read on another, and tokens may be taken out of order.
6. **Not in the vtable: rescue, the watchdog, crash recovery.**
   - Rescue and the watchdog belong to icudad, the session's owner.
   - The crash path (`icd_crash_install`) only says one line and `_exit`s. The handler reaches `write`, `poll` and
     `_exit` and nothing else; `test/handler_reach.sh` checks this. The session ends with the process, and its owner
     clears bus mastering.
   - The atexit teardown (`icd_atexit_teardown`) runs only in the process that opened the session, and never after a
     crash.
   - In a forked child every op returns `ICD_EFORK` and nothing is sent. Two checks enforce this:
     - `icd_gate` compares a process generation that the `pthread_atfork` child handler bumps. It is cheap enough for
       mapped windows.
     - Every TinyGPU op that would send also compares `getpid()` with the opener's pid, as the atexit trampoline does.
       So a child that skipped the atfork handlers still sends nothing.

     The child's copies of the session descriptors are closed at fork, so a long-lived child cannot keep the parent's
     session open after the parent closes it.

## Where macuda's call sites go

Call-site counts are `grep -F -o` substring hits over macuda's `src/*.c` outside `pci_*.c`. They include wrappers and definitions where a name is also defined there, and the cited lines are the ones that matter.

| macuda | sites | libicuda | what the import must do |
|---|---|---|---|
| `pci->cfg_read(p, off, size)` returning the value, `0xffffffff` on failure | 31 | `icd_cfg_rd(d, off, size, &v)` | Check the status. Where the value decides anything (dev.c:94-97, 106, 112, 183, 197, 222-231, 239, 308-320, 334), a failure must not read as a value. `0xffff` from a function that is not there is a value and not a failure; `icd_quiesce` handles that one. |
| `pci->cfg_write(p, off, size, val)`, **void** | 5 direct, plus `cfg_write_flush` (dev.c:26-28) | `icd_cfg_wr` returns `ICD_REFUSED` or a failure | **These must start checking**: dev.c:27 (cfg_write_flush, and so its callers at dev.c:98, 184, 198 and 316), dev.c:113 (BAR restore), dev.c:240 (link-speed target) and dev.c:315 (BAR restore in recovery). A refused PCI_COMMAND write at dev.c:184 or 198 means the card never became a bus master. A refused BAR restore at dev.c:113 or 315 means the restore failed. Both are failures of their callers, not something to ignore. A value wider than its size is now refused (audit L8). |
| `nv_rd32`, `nv_wr32`, `nv_rd_block`, `nv_wr_block` (void, or a bare value) | 85, 68, 23, 18 | `icd_rd32`, `icd_wr32`, `icd_rd`, `icd_wr` | **Keep the void style; the latch is the contract.** About 190 register accessors do not each need a check. A failure latches, and the loss check makes it visible: `icd_state`, `icd_lost_probe`. The sites that must check per call are the ones whose result ends a loop or a wait (the poll loops in flcn.c, gsp.c and submit.c). They should test `icd_state(d) != ICD_ST_OK` with the value, because a lost device reads all ones and some polls would otherwise spin to their own timeout. |
| `nv_rd32_send` and `nv_rd32_recv`, one pending slot per connection | 1 each (submit.c:362, 373) | `icd_rd_issue` and `icd_rd_take` with an `icd_tok_t` | The token is kept beside the submission it reads for. |
| `pci->bar_map(p, bar, off, size, &m)` | 4 (dev.c:144, 375, 377; tinynv.c:514) | `icd_bar_open(d, bar, off, size, &w)` | The status was already checked. Still to do: a window past its BAR, which macuda let through because `bar_size - off` wrapped, is now refused, and `off` must be 4-aligned. |
| window copy: `out->view = d->vram; out->view.off += paddr; out->view.size = sz` (mmu.c:242-244) | 1 | `icd_bar_sub(&d->vram, paddr, sz, &out->view)` | A sub-window is bounds-checked against its parent. An unchecked struct copy can name memory past the BAR. |
| `pci->dma_alloc` | 2 (mmu.c:229, pt.c:569) | `icd_dma_alloc` | Already checked. The page list is now bounded and verified. A host view (`icd_dma_t.view`, `ICD_WIN_HOST`) takes any alignment. |
| `pci->transport_dead(p)` | 11 hits, lost.c's wrapper definition among them (lost.c:28-90, submit.c:384) | `icd_state(d, why, n) != ICD_ST_OK` | One call, and it carries the first cause. |
| `pci->rescue(p, wait_s)` and `tinynv_gpu_rescue` | 5 hits, the definition among them (lost.c:34-57, tinynv.c:125) | **gone** | These sites are deleted. The ported lost.c (`icd_lost_*`) clears bus mastering at the latch for a lost window (audit L4). For a lost transport it only says so, because the owner clears bus mastering as the session ends. |
| `pci->quiesce(p)`, void | 1 direct (dev.c:384, inside `tinynv_dev_quiesce`, which gpu.c:162 and tinynv.c's teardown and handler call) | `icd_quiesce(d)` returns `ICD_BM_OFF` or `ICD_BM_UNKNOWN` | **Must check.** `ICD_BM_UNKNOWN` (a lost session, a refused write, a read-back still showing MASTER) means the card may still reach host memory. The caller must not free DMA memory on the assumption that it cannot. gpu.c:162 (`tinynv_dev_quiesce` before `tinynv_gsp_fini` frees the queues) is the site that matters. |
| `pci->reset(p)` | 2 (dev.c:100, 347) | `icd_reset` | Already checked. |
| tinynv.c `catch_the_ways_out` / `quiesce_and_continue` (a handler that calls quiesce on the shared session) | 1 | `icd_crash_install()` | The handler touches nothing. A signal inside a round trip sent macuda's handler's PCI_COMMAND write through the same socket, interleaved with the request in flight (audit gaps 1-2). |
| tinynv.c `put_the_card_down` (atexit, no owner check) | 1 | `icd_atexit_teardown(d, fn, arg)` | It runs only in the opener and not after a crash, and blocks SIGPIPE while it runs. `icd_close` unregisters it. |

## Backends

| backend | windows | caps | notes |
|---|---|---|---|
| `icd_open_tinygpu(path)` | RPC | `LIVE` | **Always guarded**: the real `${TMPDIR}tinygpu.sock` is refused (`tg_is_real_socket`); icudad owns that session. `path == NULL` reads `TINYNV_SOCKET`. The descriptor is never 0-2 and is close-on-exec, with `SO_NOSIGPIPE` and `O_NONBLOCK`, on common/tg_conn. |
| `icd_open_null(flags)` | mapped, or RPC with `ICD_NULL_RPC` | `MAPPED` unless RPC | Has no device. Config space and BARs are in memory, so both access paths run offline. |
| `icd_open_replay(prefix)` | RPC | `NO_DEVICE` | Replays macuda's recorded traces. Parsing is bounded (`ICD_REPLAY_MAX_*`), and a malformed known operation refuses the whole trace. A divergence is counted and the op still returns `ICD_OK`, as in macuda. |

`pci_sysfs.c` (Linux) is not ported. `exe_path.h` is kept verbatim.

## Tests

| test | what it covers |
|---|---|
| `test/xporttest.c` | Fault injection through mock_tg and through a peer inside the test that counts every byte that reaches it. |
| `test/replaytest.c` | The parser, with a 1500-trace seeded fuzz. |
| `test/handler_reach.sh` | Reachability from the handler. |

`make test-xport-red` builds macuda's files from a scratch copy, runs the same cases against them, and requires every
case marked RED to fail there.
