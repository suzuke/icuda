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
   faults otherwise) **latches MISUSE and sends nothing**. So does a signal handler that re-enters the transport on the
   thread inside it (`ICD_EBUSY`). Other threads wait instead (see Threads below). A deadline that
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

## Threads

The rule, as in docs/import-plan.md: **the transport serialises its own ops (each bounded by a deadline); the driver
never holds its own locks while waiting on card completion (fences, semaphores, idle).**

**The transport is thread-safe.**
- Each session has one lock, and every op holds it for its own duration only. That covers config, window, split
  read, DMA, fence and reset, on the TinyGPU, null and replay backends, and the replay's `icd_replay_*` calls.
- Every op has a deadline, so a hold is bounded. A waiting thread waits for the ops that take the lock before it,
  each bounded. The lock is not FIFO, so their number is not fixed.
- Mapped windows (`ptr != NULL`) are memory, as a card's BAR is, and take no lock.

**For the driver, this means it never holds a lock of its own while it waits for the card to finish something** (a
fence, a semaphore, going idle, a GSP reply polled in a loop). Transport calls themselves are bounded and take their own lock, so
the driver's lock only needs to cover its own state.

macuda held a global lock across card calls. Once that lock stops covering waits, llama.cpp's threads may call in
concurrently, and the transport serialises them. Before this change a second thread inside the transport latched
MISUSE and ended the session.

**Misuse is still latched:**
- a stale token or one never issued;
- an access outside its window or misaligned in it;
- a signal handler that re-enters the transport on the thread inside it. The transport is not async-signal-safe, and
  waiting there would deadlock. The re-entry is detected (the lock records its holder) and refused with `ICD_EBUSY`.

**Fork.** Every call that takes a session lock goes through `icd_lock(l, d)`, which runs the fork gate (`icd_foreign`:
generation and pid) before it touches the lock. A forked child gets `ICD_EFORK` (`icd_null_counts`: zeros;
`icd_replay_break_books_for_test`: nothing) and never waits on its copy of a lock that a thread of the parent may
have held at the fork. xporttest's `fork_locks_replay` and `fork_locks_null` fork ten times each while a parent thread
loops on the locking calls.

**Crash path across threads.**
- The handler's first act is the store that marks the process crashed.
- For TinyGPU that store is also tg_conn's stop flag (`tg_conn_set_stop`, read before every `send(2)`). A write
  running on another thread starts no new `send(2)`, so no new message header leaves after its current `send(2)`.
- The message being sent may arrive cut. icudad forwards only whole client messages and drops a cut one.
- The handler then writes its line only if fd 2 can take it at once, and `_exit`s. It no longer polls stderr for
  100 ms. `test/handler_reach.sh` also checks that every `write` in the handler's unit has the constant 2 as its
  descriptor.
- **What can still arrive.** The current `send(2)` finishes, and with a reader that keeps up one `send(2)` can carry
  the whole rest of the message being sent. Measured: a 448 MB write (seven 64 MB messages) signalled 72 MB in, with no
  pause in the reader, stopped at exactly 128 MB, the end of the second message, with no third header. This held with
  stderr a full pipe and with stderr /dev/null. So up to the rest of the current message (at most 64 MB) may still
  arrive, and icudad drops it if it is cut.
- **A residual race.** A header send whose flag read came just before the store, a window of a few instructions, still
  leaves.
- **A smaller cut** would need each `send(2)` capped in tg_conn's `tx_run`, for example at 1 MB. That changes
  common/ beyond the hook and is not done.

## Known limits (documented, not fixed)

- **`exit()` can wait for ops in flight.** The atexit teardown's quiesce takes the session lock like any op. If another
  thread is inside a call when the process exits, the teardown waits until that call is answered or misses its
  deadline.
  - An op's deadline is `timeout_ms + 50 ms x (its bytes >> 20)`, counted once for the whole op, all its 64 MB
    messages included.
  - `timeout_ms` is `ICD_TIMEOUT_DEFAULT_MS` (10 s), or `ICUDA_TIMEOUT_MS`, or `icd_set_timeout`, either of which
    allows 1 ms to 600 s.
  - So one 4 GB write under `ICUDA_TIMEOUT_MS=600000` holds the lock for up to 600 + 4096 x 0.05 = 804.8 s.
  - Other threads' ops may take the lock before the teardown, each adding its own deadline.
  - If the session is still OK, the teardown's own config ops then take up to `timeout_ms` each.
  - Once an op misses its deadline the session is LOST, and every later op, the teardown's included, fails at once.
- **handler_reach.sh does not see inline assembly.** It reads clang's call graph, the object's symbols, indirect
  branches and the IR's `write` calls. A `write` issued as an inline-asm `svc` (or `syscall`) passes all four. The
  handler's unit has none; a review of crash_handler.c must keep it so.
- **Host code can run after the signal.** When the writer thread sees the stop flag before the handler has finished,
  its call returns `ICD_ELOST` and the host's own code runs on that thread (it may log, or reach its own `exit` or
  `_exit`) until the handler's `_exit` ends the process. None of it can reach the session: the gate and the stop flag
  refuse every op.

- **A raw-fork child keeps its copy of the descriptor.** A child made without the atfork handlers (`syscall(SYS_fork)`,
  or a fork from code that bypasses libc) is refused every op by the pid check, but its copy of the session fd is not
  closed. While that child lives the session stays open after the opener closes it, and icudad does not see it end.
  `fork()` and `posix_spawn` are not affected.
- **Between `socket()` and `icd_session_fd_add` the descriptor is not yet registered.** A `fork()` on another thread
  in that window gives the child a copy the atfork handler does not close (it is made close-on-exec right after
  `socket()`, so an exec drops it). The child cannot use it, since the device does not exist yet in either process, but it can
  hold the connection open.
- **The real-socket guard is a path check.** `tg_is_real_socket` compares the path with `${TMPDIR}tinygpu.sock` before
  `connect()`.
  - It is not atomic with the connect: a path swapped between the check and the connect is not caught.
  - There is no peer check: it does not ask who listens (no `LOCAL_PEERCRED` or `LOCAL_PEERPID`).
  - It covers only this process's `TMPDIR`: a server of another user, under another `TMPDIR`, or reached through a
    link of another name, is not recognised.

  It keeps the tests and libicuda from opening the real server by accident. It is not a defence against a hostile
  local path.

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
| `icd_open_replay(prefix)` | RPC | `NO_DEVICE` | Replays macuda's recorded traces. Parsing is bounded (`ICD_REPLAY_MAX_*`), and a malformed known operation refuses the whole trace. A number is digits only: no white space, no sign. A dma line's size must fit its page count, and a recorded buffer smaller than the size asked for is refused (`ICD_REFUSED`), never handed out short. Any other divergence is counted and the op still returns `ICD_OK`, as in macuda. |

**The recorder** (`icd_record_start`, `include/icuda_record.h`; `src/pci_record.c`) is not a backend. It interposes on an
open session (its ops swapped, its context kept: one latch, one serial) and writes every op with its result in the
replay's format. DMA views are handed out unmapped while it records, so host memory the device wrote and the driver reads
through a view (GSP-RM's queues) is recorded too; that half never crosses the socket, so icudad could not record it.
`tinynv_init` starts it under `ICUDA_RECORD=<prefix>`. It is bounded (`ICUDA_RECORD_MAX_MB`, the replay's own bounds) and
stops cleanly past a bound. The trace is published without replacement from `.part` only at the finish: close, or exit in the opener, never
after the crash handler. A trace it wrote says `# icuda-record: live` when the session was live, and the replay then
opens with `ICD_CAP_LIVE`, so the driver takes the branches it took on the card. In such a trace alone, a config read of
a place and value already held may be stepped over, because the start-up wait's PCI_COMMAND check runs on wall time.
Runbook: `docs/boot-trace.zh-TW.md`.

`pci_sysfs.c` (Linux) is not ported. `exe_path.h` is kept verbatim.

## Tests

| test | what it covers |
|---|---|
| `test/xporttest.c` | Fault injection through mock_tg and through a peer inside the test that counts every byte that reaches it. |
| `test/replaytest.c` | The parser, with a 1500-trace seeded fuzz. |
| `test/drv/test_record.c`, `test/record-roundtrip.sh` | The recorder on mock_tg through icudad, its trace replayed: 0 divergences, the must-diverge cases, bounds, the atomic finish, `ICUDA_RECORD` on and off; then a recorded open replayed by test_dev (`make test-record`). |
| `test/handler_reach.sh` | Reachability from the handler, and that every `write` in its unit goes to fd 2. |

`make test-xport-red MACUDA=/path/to/macuda` builds from the macuda commit pinned in `toolchain/pins.env`
and requires every case marked RED to fail there. It also runs the cases added after review at the iCuda
revisions `RED1` and `RED2` in the Makefile and requires each to fail at its corresponding revision.

`make test-tsan` runs the concurrency cases under ThreadSanitizer:
- xporttest `threads`, `null_threads` and `waits_behind`;
- replaytest `threads`.

The signal cases are not run under TSan, because TSan defers asynchronous signals.
