# Audit: modules A (transport) and B (teardown and loss)

Source: macuda `523fe40` (`cuda-shim/libtinynv`). Reference server: macuda
`tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c`. Reference protocol: iCuda `common/tg.h`, `common/tg.c`
at `8cf8f47`. Audited 2026-11-19 against the checklist in [import-plan.md](../import-plan.md). This was a read-only
audit: neither repo was modified.

## What was run (evidence)

- **macuda's own tests, rebuilt with `-fsanitize=address,undefined -fno-sanitize-recover=undefined`.** They ran in a
  `mktemp` copy of `cuda-shim/libtinynv`, with the Makefile's isolating environment (`TINYNV_EMERGENCY_BM=0`,
  `TINYNV_WATCHDOG=0`, `TINYGPU_APP=/nonexistent/...`, `TINYGPU_SERVER_SCRIPT=/nonexistent/...`) and `TMPDIR` pointed
  at a scratch directory. All passed, with no sanitizer report:

  | test | checks |
  |---|---|
  | test_tg_dead | 32/0 |
  | test_tg_sigpipe | 4/0 |
  | test_lost | 40/0 |
  | test_teardown_lost | 24/0 |
  | test_bmclear | 25/0 |
  | test_watchdog | 177/0 (80 s) |
  | test_teardown_term | 4/4 |

  The real server pid (`pgrep -f "TinyGPU server"`) was 57296 before and after every run. No `tinynv-bmclear` or test
  process was left behind.
- **One probe, outside both repos.** It linked the real `pci_tinygpu.c` against a stand-in server on a fresh
  `/tmp/icuda-audit.*` socket. Two results, used as evidence below:
  - **reentry:** the client is blocked in an MMIO_READ round trip, and a signal handler calls `p.quiesce()`, as
    `quiesce_and_continue` does. The server then saw `CFG_WRITE off 0x4 size 2 val 0`, with PCI_COMMAND at 0x0407.
    The quiesce turned off memory decode, not only bus mastering. The process then hung, and the probe's 8 s bound
    killed it.
  - **longmsg:** an error reply with a 300-byte message. The client read 255 bytes. The next call parsed the remaining
    message bytes as a reply header and hung, and the 8 s bound killed it.
- Everything else is by code reading, and each finding says which kind of evidence it rests on.

## Counts

| severity | count |
|---|---|
| critical | 1 |
| high | 5 |
| medium | 8 |
| low | 17 |

**The ranking rule.** Severity is ranked by consequence *and* by whether today's code reaches it on a realistic
trigger.

- **Critical:** can panic the Mac or corrupt the card on a trigger that happens in ordinary use (a Ctrl-C, a crash, a
  kill) with today's code and today's server.
- **H1, H4 and H5 have critical consequences** (server.c executing arbitrary bytes, a server overflow that ends the
  session with BM on, a GSP unload under a running parent). They are ranked **high** only because their triggers are
  narrow or latent:
  - H1 needs a signal handler without `SA_RESTART`, or a non-conforming peer;
  - H4 is reached by no default path on the cards booted so far;
  - H5 needs a fork that exits with `exit()`.

  Treat them as **must fix before import**, not as optional.

---

## Critical

### C1. Every teardown entry talks on the session socket with no exclusion against an RPC already in flight

- **Where:**
  - `src/tinynv.c:285-312` (`quiesce_and_continue`), `:302` (pre-quiesce), `:304` (full teardown), `:145-191`
    (`put_the_card_down`), `:329-330` (atexit plus handlers);
  - `src/pci_tinygpu.c:269-301` (`rpc`, no lock, no in-flight flag), `:489-498` (`tg_quiesce`).
- **What happens:** the socket carries exactly one conversation and nothing marks a request as in flight. The handler
  is installed for SIGABRT/SEGV/BUS/INT/TERM, and atexit also runs `put_the_card_down`. Both reuse that socket, and
  `g_lock` is never taken: the handler cannot take it, and atexit does not.
- **Three concrete shapes:**
  1. **Same thread, round trip outstanding.** Only an *asynchronous* signal can arrive while the driver's own thread
     is blocked in `recv`: SIGINT, SIGTERM, or a signal sent by `kill`. A synchronous SEGV, BUS or `abort()` on that
     thread cannot happen mid-`recv`; a crash on another thread is shape 3. The handler's first request reads the
     interrupted call's reply. Every reply after that is off by one or more, at byte granularity once a reply with a
     tail is involved.
     - With `booted && !exec_ready` (Ctrl-C during the boot), the pre-quiesce at `:302` runs first. `tg_quiesce` then
       writes `stale_resp0 & ~MASTER` into PCI_COMMAND. This is the case the probe reproduces. *Demonstrated:* 0x0000
       was written, which turns off MEM/IO decode, and then the process hung.
     - With `exec_ready` (Ctrl-C or SIGTERM during inference, the common case), the whole orderly teardown runs on the
       shifted stream: `tinynv_exec_idle` (30 s + 30 s waits), the GSP unload RPCs, and the quiesce at the end of
       `gpu_close`. Every register value the teardown acts on can be another call's, the quiesce's read-back
       included.
  2. **Same thread, partial request on the wire.** An asynchronous signal, as in 1, lands while `tg_wr_block` is in
     the middle of a payload.
     The handler's 33-byte headers become MMIO_WRITE payload, which server.c writes into the BAR at the target offset.
     If the remaining payload is shorter than what the handler sends, server.c parses the rest from mid-structure as
     new requests. That can be CFG_WRITE with arbitrary offset and value (BAR relocation, BM re-enable), RESET under
     DMA, or MMIO_WRITE with a u32 bar index that server.c uses unchecked (`server.c:237, :245`), which crashes the
     server: the session ends with BM on, the 2026-11-18 shape. Otherwise the handler waits forever for a reply
     (H2).
  3. **Another thread.** Three routes:
     - SIGINT/SIGTERM go to any thread, and llama.cpp has many;
     - a SIGSEGV, SIGBUS or SIGABRT on a CPU worker runs the handler on that thread while the CUDA-calling thread sits
       in an RPC;
     - `exit()` from main while workers are still in the driver runs atexit beside them.

     Either way the two threads interleave sends and receives at arbitrary byte boundaries, with the outcomes of 1 and
     2.
- **Evidence:** shape 1 demonstrated (probe *reentry*); shapes 2 and 3 by code reading, using server.c's framing.
- **Decision: rewrite.** No local patch makes "speak on a stream someone may be mid-message on, from a signal handler"
  safe. The safe design:
  - **In iCuda,** icudad holds the server connection. A crashed or killed client is just a dropped icudad connection,
    and icudad quiesces on its own, intact stream. libicuda's handler does nothing on the socket: at most it writes
    one byte to icudad, or nothing at all.
  - **Interim, if a libicuda must ever run without icudad,** three pieces:
    - an atomic in-flight word (owner tid plus state) around every request and reply;
    - a handler that only touches the socket when no transfer is in flight on any thread. Otherwise it leaves BM to
      the watchdog, which is armed by then;
    - SIGINT/SIGTERM teardown deferred to a library thread, woken by a self-pipe, that takes `g_lock`. The handler
      does only async-signal-safe work.

---

## High

### H1. A broken stream is not treated as a lost server: replies are misattributed instead of latched

- **Where (`src/pci_tinygpu.c`):**
  - `:239`: EINTR returns failure after `off` bytes and latches nothing. `off > 0` is reachable whenever a multi-call
    send or receive is interrupted between calls.
  - `:284-286`: `recvmsg` EINTR, or a short read, returns "short reply" without latching.
  - `:256-258` and `:292-294`: error messages are capped at 255 bytes, and the rest of `resp0` is left on the socket.
  - `:298`: an MMIO_READ readout is taken as the caller's `n` without checking `resp0 == n`.
- **What happens:** any of these leaves the client and server out of step while the transport goes on as if healthy.
  - A partial request makes server.c execute arbitrary bytes, with the outcomes of C1 shape 2.
  - A partial reply makes later reads return other calls' bytes, and those values drive register writes and the
    watchdog's 'C'.
  - Triggers: a host signal handler installed without `SA_RESTART`; a reply from a non-conforming peer (icudad, a
    future server.c). The real server today sends only one error message, under 255 bytes (`server.c:195`).
- **Evidence:** the over-long message demonstrated (probe *longmsg*, hang); EINTR and recvmsg by code reading.
- **Decision: fix**, in the shared protocol layer:
  - EINTR is retried to completion, as `common/tg.c:114-132` already does.
  - Any short transfer or timeout latches the loss.
  - Each reply is checked against the framing table: error message length up to `TG_MAX_ERRMSG` or latch, as icudad
    does at `icudad.c:343`; MMIO_READ `resp0 == arg1`; exact fd presence.

### H2. No wait on the server is bounded

- **Where (`src/pci_tinygpu.c`):** `:232-246` (`xfer_all`), `:284` (`recvmsg`), `:703-725` (the socket gets buffer
  sizes and no `SO_RCVTIMEO`/`SO_SNDTIMEO`). Nothing in `src/` sets a timeout or polls.
- **What happens:** a wedged server, as in H3 of stability-hypotheses (blocked in an uninterruptible IOKit call),
  hangs the client in `recv` forever. That includes inside the crash handler and atexit, where C1 sends it. The
  Python branch had a 60 s select (H3 "client side fixed"); the C port lost it.
- **Decision: fix.**
  - Give every call a deadline (`poll` before each transfer). Expiry latches the loss, because a stream cannot resync
    mid-reply, and says so.
  - **Trade-off, for review:** a client that latches and then exits ends the session with BM on once the server
    recovers. The watchdog's single client-gone clear (M7) then fails against a server that is still wedged. In iCuda
    this is icudad's to own: it keeps its server connection and clears BM once the server answers.

### H3. Calls that are not async-signal-safe are reachable from the crash handler

Line by line, from `quiesce_and_continue` (`tinynv.c:285`):

| reachable call | where | why unsafe |
|---|---|---|
| `tinynv_dev_quiesce` → `tg_quiesce` → `rpc` | dev.c:383 → pci_tinygpu.c:489 → :269 | shared stream (C1); `tinynv_fail`'s `vsnprintf` (err.c:22); `tg_lose`'s `snprintf`/`fprintf`/`strerror` (pci_tinygpu.c:212-213, :241-242) |
| `tinynv_dump_host_writes` | tinynv.c:261-283 | `getenv`, `snprintf`, **`fopen` (malloc)**, up to ~65.5k `fprintf` lines, `fclose` |
| `put_the_card_down` | tinynv.c:145-191 | `fprintf` (:156, :181); `getenv` (:179) |
| ↳ `tinynv_exec_idle` | exec.c:2017 → `exec_flush` exec.c:1488, `exec_wait` exec.c:562 | shared-stream RPCs (C1); waits of 30 s + 30 s; `tinynv_fail` (`vsnprintf`) |
| ↳ `tinynv_exec_fini` | exec.c:3400-3440 | 10 × `fprintf`, `free` |
| ↳ `tinynv_gpu_close` | gpu.c:145-166 | in order: `tinynv_gpu_unload` (gpu.c:104-130: 3 × `fprintf`, `getenv`, then the GSP unload RPCs), `tinynv_dev_quiesce`, `tinynv_tensor_cleanup` (tensor_unlock.c:394), `tinynv_gsp_fini` (gsp.c:1885: `free`), `tinynv_flcn_fini` (flcn.c:476: 3 × `free`) |
| `tinynv_gpu_note_transport` → `latch` | lost.c:61 → :41-58 | `fprintf`, `fflush`; `fcntl(F_FULLFSYNC)`/`fsync` are safe but slow |
| `tinynv_gpu_rescue` → `tg_rescue` | lost.c:34 → pci_tinygpu.c:522-586 | `getenv` (:527, :533); `snprintf` (:536); **`posix_spawnattr_init` (:542) and `posix_spawn_file_actions_init`/`addopen` (:549, :339-347) allocate**, since on macOS both types are `void *` (SDK `spawn.h:51-52`); `fprintf` + `strerror` (:529, :555, :559, :578-583) |
| `put_down_lost` | tinynv.c:117-136 | `fprintf`; 6 s bounded wait (`waitpid`, `nanosleep`: safe) |
| re-raise | tinynv.c:308-311 | `fprintf` (unsafe); `sigaction`, `raise` (safe) |

- **How each row was classified:** the rows for tinynv.c, lost.c, pci_tinygpu.c and err.c were read line by line.
  The rows for exec.c, gpu.c, gsp.c, flcn.c and tensor_unlock.c (modules C and D) were classified by grepping the
  named function bodies for `malloc`/`calloc`/`free`, stdio, `getenv`, `tinynv_fail` and `pthread_*`. Their callees,
  the GSP unload RPC path included, were not walked.
- **No library mutex:** none of those files takes a `pthread_mutex` or condition variable, so the deadlock risk on
  this path is the allocator's and stdio's internal locks, not a driver lock. `g_lock` is never taken, which is C1's
  problem, not a deadlock.
- **What happens:** SIGABRT raised from libmalloc's corruption detector, or SIGSEGV inside malloc, re-enters malloc
  through `fopen` or `posix_spawnattr_init` while the zone lock is held. The result is a deadlock (the process hangs
  with the session open) or a nested abort that dies before the clear.
- **Decision: rewrite**, as part of C1. The handler may do only `write(2)` to a pre-opened fd, a `posix_spawn` with
  attrs and file actions prepared at open (they are immutable once built, so the spawn allocates nothing new in the
  caller), `sigaction`/`raise`/`_exit`, and atomic stores. All logging moves to after the spawn, using `write(2)` of
  preformatted text.

### H4. The MMIO_WRITE payload is not capped at server.c's 64 MB bulk buffer

- **Where:**
  - `src/pci_tinygpu.c:410-415` (`tg_wr_block`: any `n`, one request);
  - `src/mmu.c:41-48` (`zero_vram`: "one write for the whole range");
  - `server.c:244` (`recvall(fd, g_bulk_buf, req.arg1)` into the static `g_bulk_buf[64 MB]`, before `validate_bar`).
- **What happens:** a zeroed, CPU-visible VRAM allocation over 64 MB inside the BAR1 window makes server.c write
  `arg1 - 64 MB` bytes past `g_bulk_buf`. That corrupts or crashes the server, which ends the session with BM on.
  Candidates: a large-BAR card, `tinynv_mm_reserve_cpu_region` with a larger arena, or any future caller.
- **Evidence:** code reading. *Latent*: no write over 64 MB was found on the paths traced. Each zeroed allocation
  goes to `zero_vram` as one MMIO_WRITE when it lies inside the BAR1 window. What was traced:
  - the 64 MB descriptor region (`exec.c:3316`, with `TINYNV_ARENA_DMA` on by default) is allocated without CPU
    access, so it is not contiguous and not zeroed through the BAR (`pt.c:524`, zero = 0);
  - with `TINYNV_ARENA_DMA=0` the region is 3.5 MB;
  - the boot's CPU pools are 4 MB (`mmu.c:307`) and 1.5 MB (`exec.c:3314`);
  - the GR context buffers are contiguous and zeroed (`gsp.c:975`, `:1357`, `:1371`). Their sizes come from GSP-RM
    (`gsp.c:953-956`, `KGR_GET_CONTEXT_BUFFERS_INFO`) and **nothing bounds them**. On every card booted so far they
    were under 64 MB, or the boot would have overflowed the server; the code says "about seven megabytes per compute
    channel" (`gsp.c:1362-1366`).

  A firmware reporting a larger buffer, or a large-BAR card that zeroes a bigger contiguous allocation, makes it
  live.
- **Decision: fix** in the transport: chunk MMIO_WRITE (and MMIO_READ) at `TG_MAX_PAYLOAD`. iCuda's `tg_req_check`
  refuses such a request at icudad (`tg.h:65`), but a refusal there drops the client, so the client must chunk.

### H5. A forked child that exits with exit() tears down the parent's live session

- **Where:** `src/tinynv.c:145-191` and `:329`: `put_the_card_down` has no owner-pid check, and `g_dev.booted` is
  inherited. `src/pci_tinygpu.c:606-610` and `:722`: the socket and the watchdog pipe survive a fork by design.
- **What happens:** the host forks a worker that later returns from main or calls `exit()`. The child's atexit runs the
  full teardown on the shared socket: drain, GSP unload (Ampere), BM off, all under the running parent. Its bytes
  interleave with the parent's (C1 shape 3). The pipe semantics then say 'C' for both. test_watchdog's "fork" and
  "refork" cases drive the transport directly, not `tinynv.c`, so they do not see this.
- **Decision: fix.**
  - Record the opener's pid at boot.
  - In a different pid, teardown and handlers are a no-op, and the inherited session is left untouched, neither
    closed nor quiesced.
  - The cleaner rule: a session is not usable across fork at all. A `pthread_atfork` child handler marks it foreign,
    and any call from the child fails.

---

## Medium

- **M1. The emergency clear starts after two synced log lines.**
  - Where: `pci_tinygpu.c:209-225` (`tg_lose`: `fprintf` + `F_FULLFSYNC`), then `lost.c:41-58` (`latch`: `fprintf` +
    `F_FULLFSYNC`), and only then the spawn at `lost.c:57`. On the crash path `tinynv_dump_host_writes`
    (`tinynv.c:303`) also runs before `put_the_card_down` latches.
  - What happens: a full fsync of a regular-file stderr flushes the drive cache, which can take tens of milliseconds
    or more, while the DART storm is running. Step B measured 6 faults in 200 ms; part of that is likely this.
  - Decision: **fix**. Spawn first, then log and fsync.
- **M2. SIGPIPE from stderr.**
  - Where: `pci_tinygpu.c:213`, `lost.c:44`, `tinynv.c:156, :308`.
  - What happens: `llama-cli 2>&1 | tee log` plus Ctrl-C. `tee` dies with the process group, and the first `fprintf`
    in the teardown raises SIGPIPE at its default, killing the client before quiesce or rescue. It falls back to M4
    (about 1 s storm). The socket and the pipe are covered (SO_NOSIGPIPE at `:719-721`, F_SETNOSIGPIPE at `:656`);
    fd 2 is not.
  - Decision: **fix**. Block SIGPIPE with `pthread_sigmask` for the teardown and handler, and treat EPIPE on fd 2 as
    "no log".
- **M3. The MAP_SYSMEM_FD reply is trusted.**
  - Where: `pci_tinygpu.c:279-289` and `:432-470`. Unchecked:
    - `resp0` is never checked against `>= size`, a page multiple, non-zero, or a cap;
    - `calloc` is unchecked (`:448`), and `npages == 0` is accepted as success;
    - `MSG_CTRUNC` is not checked, and a second `SCM_RIGHTS` fd overwrites the first, which leaks (`:287-288`);
    - an fd that arrives with a non-zero status leaks (`:291-296` return before any close);
    - the received fd has no close-on-exec in the window up to `:443`;
    - the `nseg` loop (`:466`) has no bound.
  - What happens: a short `resp0` gives the caller a smaller buffer than it asked for, so the driver writes past the
    mapping (SIGSEGV or SIGBUS, which is C1's path).
  - Decision: **fix** with a shared reply check (see the interface section).
- **M4. Writes outside a window fail silently.**
  - Where: `pci_tinygpu.c:376-428` and `tinynv_pci.h:75-106` check no `off + n` against `m->size`, and `m->off + off`
    can wrap. In `tg_bar_map` (`:421-423`), `size = bar_size - off` underflows when `off > bar_size`, and the bound
    check then passes on the wrapped sum.
  - What happens: server.c drops a posted write that fails `validate_bar` without a reply (H5 of
    stability-hypotheses), so a bad offset looks like a GPU hang 30 s later.
  - Decision: **fix**. Use an overflow-safe bound check at the window, and a sticky error.
- **M5. Results are discarded.**
  - Where: `tg_cfg_write` ignores `rpc`'s status (`pci_tinygpu.c:357-362`). The vtable's `cfg_write`, `wr32` and
    `quiesce` return `void` (`tinynv_pci.h:22, :54, :61`).
  - What happens: a failed PCI_COMMAND write during boot, or an unconfirmed quiesce, cannot be seen by the caller.
    `tg_quiesce` tells only the watchdog.
  - Decision: **fix** in the interface. Every op returns a status, and quiesce returns "BM confirmed off" or
    "unknown".
- **M6. Signal dispositions.**
  - Where: `tinynv.c:212-213, :308-320`.
  - What happens, four ways:
    - It installs over an inherited `SIG_IGN`; background jobs started from `sh` scripts have SIGINT ignored. An
      ignored signal then tears the card down, and the process carries on with no device.
    - It re-raises into the host's previous handler, which may return: llama-server's SIGINT is a graceful stop. The
      process keeps running with `torn_down = 1`, other threads still calling in, and the driver's handler gone.
    - `sa_mask` is empty, so SIGTERM nests inside SIGINT's teardown.
    - There is no `SA_ONSTACK`, so a stack-overflow SIGSEGV never reaches the handler.
  - Decision: **rewrite** with C1. Skip signals that were SIG_IGN, block all caught signals during the handler, use an
    alternate stack, and in iCuda let icudad own the outcome.
- **M7. The watchdog's client-gone clear is tried once.**
  - Where: `tools/tinynv_bmclear.c:494-503`: reply timeout 8 s, hard timeout 10 s.
  - What happens: a server still finishing the dead session after 10 s leaves BM on. This is a documented gap
    (roadmap, "Done: M4").
  - Decision: **fix if bmclear `--watch` is kept**: retry with backoff to a bounded total, as the server-death branch
    does. In iCuda, icudad replaces `--watch`.
- **M8. There are no ordering barriers on the mapped-pointer path.**
  - Where: `tinynv_pci.h:75-80, :99-106`. `nv_wr32` on `ptr` is a bare volatile store.
  - What happens: macuda never takes this path on macOS, because every TinyGPU access is a syscall. With iCuda's own
    DriverKit backend, BARs map as Device-nGnRE. A doorbell store after normal-memory stores to host DMA buffers
    (GPFIFO, QMD) needs a `dmb oshst` or `dsb st` first, or the GPU can fetch stale entries.
  - Decision: **fix** before the second backend: an explicit `wmb()` in the interface, a no-op for RPC.

## Low

| id | where | finding | decision |
|---|---|---|---|
| L1 | pci_tinygpu.c:94-95, :384-399; tinynv_pci.h:81-90 | split read: one pending slot per connection, the contract held only by a comment; split reads on two windows return each other's values | fix: tokens (interface) |
| L2 | pci_tinygpu.c:448, :660, :727 | `calloc` results unchecked | fix |
| L3 | lost.c:42-43; tinynv.c:43-56 | `g->lost`, `booted`, `exec_ready`, `torn_down` read from the handler as plain `int` | fix: `_Atomic` / `sig_atomic_t` |
| L4 | lost.c:41-59 | a lost window or card latches, but BM is cleared only at teardown; nothing more is submitted, so quiesce at the latch | fix |
| L5 | pci_tinygpu.c:482-485 | FLR after a 'C' does not re-arm the watchdog, even though the kernel restores COMMAND (benign today: boot writes MASTER again and says 'A') | keep, note |
| L6 | pci_tinygpu.c:311-313 | a full non-blocking pipe drops an 'A' silently (would need over 16 KB unread) | keep |
| L7 | tinynv_bmclear.c:381-388 | lock file `open(O_CREAT)` with no `O_NOFOLLOW` or owner check, in the socket's directory; with a socket in a shared directory another user can hold it and stall every clear until the alarm | fix |
| L8 | tinynv_bmclear.c:440, :568-576, :595 | writes `cmd & ~MASTER` without a 16-bit mask; `atoi`/`atof` arguments; `alarm((unsigned)…)` overflow for huge values | fix |
| L9 | pci_tinygpu.c:533-534, :634-635 | `TINYNV_BMCLEAR_HELPER` is read at crash time; a relative value resolves against the crash-time cwd (`posix_spawn` does no PATH search) | fix: resolve at open |
| L10 | pci_tinygpu.c:58-59 | `strcat` into `looked`: sized correctly (3 × PATH_MAX + 8) but fragile | fix (bounded append) |
| L11 | pci_tinygpu.c:121, :171-176, :275 | `g_rs` read non-atomically | keep (stats only) |
| L12 | tinynv_pci.h:93-105 | mapped block copies cast `dst`/`src` to `uint32_t *` (unaligned is UB) and use byte-wide MMIO for tails | fix (with M8) |
| L13 | pci_replay.c:338, :605 | `blob_off + len > blob_len` can wrap and pass, then `memcpy` out of bounds | fix |
| L13 | pci_replay.c:412-417, :452, :459-480 | `npages` from the trace unbounded and allocation results unchecked; `TINYNV_REPLAY_WINDOW` via `atoi`; `ftell` failure not handled | fix |
| L13 | pci_replay.c:82-93 | `kind_of` matches by prefix ("m" is mmior) | fix |
| L13 | pci_replay.c:393-401 | `rp_bar_map` has no window bound | fix |
| L13 | pci_replay.c:489-561 | the `tinynv_replay_*` API casts any backend's ctx to `replay_t` | fix |
| L14 | pci_sysfs.c:137-142 | `sf_quiesce` misses a size-2 all-ones read (0xffff), the bug `tg_quiesce` documents; writes 0xfffb | fix if imported |
| L14 | pci_sysfs.c:43-48 | cfg `size` unchecked; `pread(&v, size)` with size > 4 overflows `v` | fix if imported |
| L14 | pci_sysfs.c:155-172 | `bdf` unvalidated in root-only sysfs paths | fix if imported |
| L14 | pci_sysfs.c:107 | `calloc` unchecked | fix if imported |
| L15 | pci_tinygpu.c:568-585 | a host that reaps all children (`SIGCHLD` = `SIG_IGN`, or `waitpid(-1)`) takes the rescue's status or the watchdog (documented gap) | keep, note |
| L16 | tinynv_bmclear.c:171, :373 | the one-shot helper's `pid_alive(old_pid)` can see a reused pid and refuse to start a server; the watchdog uses NOTE_EXIT and is unaffected | keep |
| L17 | pci_tinygpu.c:615-619, :701-722 | close-on-exec set after `socket()`/`pipe()`, not atomically (macOS has neither SOCK_CLOEXEC nor pipe2; documented and accepted) | keep |

(L13 and L14 each cover several sites; they count as one finding each.)

---

## Checklist coverage, per file

| checklist item | pci_tinygpu.c | tinynv.c teardown | lost.c | tinynv_bmclear.c | exe_path.h | pci_replay.c | pci_sysfs.c | tinynv_pci.h |
|---|---|---|---|---|---|---|---|---|
| outside lengths and offsets validated, overflow-safe | H1, H4, M3, M4 | n/a | ok | ok (reads 17 bytes; message ≤ 255 bytes with SO_RCVTIMEO; fresh stream) | ok | L13 | L14 | M4 |
| error paths fail closed, release in order | H1 (does not fail closed), M3 (fd leak) | C1 | ok (lost card: no write) | ok: writes only when MASTER is set and reads back | ok | ok | L14 | M5 |
| signal handlers async-signal-safe | H3 (tg_rescue, tg_lose) | C1, H3, M6 | H3 (latch, rescue) | ok: `on_alarm` is `write` + `_exit` | n/a (documented "never from a handler"; resolved at open) | n/a | n/a | n/a |
| threads: shared state locked or atomic; no lock held across a card call | C1 (no lock at all in rpc) | C1 (handler and atexit without g_lock), L3 | L3 | single-threaded | n/a | n/a | n/a | L1 |
| fds: CLOEXEC, ≥ 3, not leaked across spawn | good: `tg_fd_high`, `CLOEXEC_DEFAULT`, `tg_child_stdio`; L17; M3 (shm fd) | n/a | n/a | good: lock O_CLOEXEC, spawn CLOEXEC_DEFAULT, log fd dup'd | n/a | n/a | O_CLOEXEC ok | n/a |
| no UB | M4 (wrap) | ok | ok | L8 | ok | L13 | L14 | L12 |
| every wait bounded with a message | H2 | H2 via C1; drain 30 s ×2 bounded; rescue 6 s bounded | ok | ok: alarm on every clear; `watch()` intentionally unbounded, waiting for the client | n/a | n/a | n/a | n/a |

### The requested cross-cuts

- **Server reply validation (what the client trusts).**
  - The header is trusted for status, `resp0` and `resp1`.
  - `resp0` is trusted as the error-message length, capped at 255 without draining the rest (H1).
  - `resp0` is trusted as the DMA size (M3), and `resp1` as the BAR size (`:369`; used for window bounds, so a lying
    server can only widen its own window).
  - The MMIO_READ length is never checked against `resp0` (H1).
  - The DMA page list is trusted as IOVAs for the GPU's page tables. That is acceptable, because the server is the
    root of trust for the device, but its walk must be bounded (M3).
- **Posted-write and split-read ordering.** Correct as long as the stream is intact.
  - server.c is single-threaded and executes in arrival order.
  - A posted MMIO_WRITE before a CFG_WRITE or a read executes first, and a read is a round trip, so `tg_quiesce`'s
    read-back is a real fence for the config write.
  - A split read's value is as of its *send*: later posted writes run after it on the server. Callers must rely on
    exactly that.
  - `rpc()` drains a pending split read before its own request (`:271`), which also keeps C1 shape 1 safe in the one
    case where the interrupted call was a split read with its reply still unread.
  - The hazards are C1, H1, and L1.
- **SIGPIPE.**
  - Covered: the socket (`SO_NOSIGPIPE` `:719-721`, `MSG_NOSIGNAL` fallback `:227-231`), the pipe (`F_SETNOSIGPIPE`
    `:656`), the helper (`signal(SIGPIPE, SIG_IGN)` bmclear `:578`), and the server the helper starts (SIGPIPE reset to
    its default, deliberately, `:296`).
  - Not covered: fd 2 (M2).
- **fd hygiene across posix_spawn.** Good, and should be kept as is.
  - Both spawns use `POSIX_SPAWN_CLOEXEC_DEFAULT`.
  - stdio is explicit: `/dev/null` in, the client's fd 2 or `/dev/null` out (`tg_child_stdio`).
  - Session fds never sit on 0-2 (`tg_fd_high`); the watchdog's read end is dup'd to 3; the socket path goes in the
    environment, not argv.
  - Gaps: the received shm fd's CLOEXEC window (M3), and the non-atomic CLOEXEC (L17, accepted).
- **The watchdog's pipe protocol and flock.**
  - Sound design: last byte wins, 'A' is sent *before* every MASTER write and DMA map, 'C' only on a read-back that
    shows MASTER off, EOF means no process holds the session.
  - Weaknesses: the single client-gone clear (M7), drop on a full pipe (L6), FLR not re-arming (L5), and concurrent
    processes in one session (subsumed by H5).
  - The flock serialises all clears and gives one server start. It is bounded by the alarm, and a waiter never starts
    a server. Lock-file hardening is L7.
- **Every wait bounded.**
  - Client transport: no (H2).
  - Rescue wait: bounded (`:562-585`).
  - Teardown drain: 30 s + 30 s.
  - bmclear: every clear has an alarm; `watch()` waits on the client by design.

### Framing compared with `common/tg.h`

- Matches server.c and `tg.h`: request and reply layout (33/17 packed), the command numbers, MMIO_WRITE posted
  (header and payload in separate sends), MAP_SYSMEM_FD as one `recvmsg` with the fd on status 0, MMIO_READ's tail of
  `arg1` bytes, bar index 0-5 (checked in `tg_bar_info`).
- Departs from `tg.h`:
  - it caps the error message at 255 instead of `TG_MAX_ERRMSG`, without draining (H1);
  - it has no `TG_MAX_PAYLOAD` cap (H4);
  - it has no offset+length wrap check (M4);
  - `CMD_PING` exists in the enum, and server.c would answer it with status 1. It is never sent.
- iCuda's `tg_resp_tail` (`tg.h:92`) returns `resp0` unbounded for an error reply. Only `icudad.c:343` enforces
  `TG_MAX_ERRMSG`, inline. Move that into a shared reply check (below).

---

## Per-file verdicts

| file | verdict | one-line reason |
|---|---|---|
| include/tinynv_pci.h | **rewrite (reshape)** | the per-window "pointer or call" duality is right; void ops, TinyGPU-only `transport_dead`/`rescue`, a single split-read slot and no bounds or barriers are not |
| src/pci_tinygpu.c | **rewrite** on common/tg | the stream engine lacks deadlines, exclusion and fail-closed framing (C1, H1, H2, H4); keep its hard-won policies verbatim: SO_NOSIGPIPE, `tg_fd_high`, the latched sticky loss, the pending drain, 'A' before the write, CLOEXEC_DEFAULT spawns, `tg_child_stdio` |
| src/pci_replay.c | **keep, fix** (L13) | test-only backend with sound semantics; bound the trace parsing and fuzz it |
| src/pci_sysfs.c | **do not import** (fix L14 if ever needed) | Linux-only, not an iCuda target |
| src/lost.c | **keep, fix** (M1, L3, L4) | the classification (server, then card, then window, cheapest evidence first) is sound; reorder the rescue before logging |
| src/tinynv.c (teardown, handlers, atexit) | **rewrite** | C1, H3, H5, M6: the handler must not drive the socket or allocate; teardown belongs to icudad, or to a library thread under the lock |
| tools/tinynv_bmclear.c | **keep the one-shot clear, fix** (M7, L7, L8); `--watch` superseded by icudad | `clear()` (read first, write only if MASTER, read back, alarm, flock, never a second server) is the launchd "icudad died" helper the design asks for |
| src/exe_path.h | **keep** (L9 is a caller fix) | small, bounded, resolved outside handlers |

---

## Interface recommendation for iCuda's transport

**Shape: keep "mapped pointer or RPC", per BAR window, and fix what is around it.** A BAR is the right unit. TinyGPU
gives RPC for every BAR. An own DriverKit dext can map BAR0 and BAR1 straight into the process, so a doorbell becomes
one store. A future backend may map one and not the other. So:

```c
typedef struct icd_bar {
  volatile uint32_t *ptr;      // non-NULL: mapped (DriverKit). NULL: every access is a call through ops
  uint64_t size;               // the window; every inline access is bounds-checked against it, overflow-safe
  const struct icd_bar_ops *ops; void *ctx; int index;
} icd_bar_t;
struct icd_bar_ops {           // all return 0 or a latched error; no silent void
  int (*rd)(icd_bar_t *, uint64_t off, void *dst, size_t n);        // round trip; ordered after every prior write
  int (*wr)(icd_bar_t *, uint64_t off, const void *src, size_t n);  // posted, ordered; may be batched until the next rd/fence
  int (*rd_issue)(icd_bar_t *, uint64_t off, icd_tok_t *);          // split read by token (several may be in flight)
  int (*rd_take)(icd_bar_t *, icd_tok_t *, uint32_t *v);
};
struct icd_dev_ops {
  int (*cfg_rd)(icd_dev_t *, uint32_t off, uint32_t size, uint32_t *v);
  int (*cfg_wr)(icd_dev_t *, uint32_t off, uint32_t size, uint32_t v);
  int (*bar_open)(icd_dev_t *, int bar, uint64_t off, uint64_t size, icd_bar_t *out);
  int (*dma_alloc)(icd_dev_t *, size_t, icd_dma_t *); void (*dma_free)(icd_dev_t *, icd_dma_t *);
  int (*fence)(icd_dev_t *);   // every posted write has landed
  void (*wmb)(icd_dev_t *);    // host-memory stores before the next BAR store: dmb oshst on mapped, no-op on RPC
  int (*quiesce)(icd_dev_t *); // ICD_BM_OFF (read back) or ICD_BM_UNKNOWN; never void
  int (*reset)(icd_dev_t *);
  int (*state)(icd_dev_t *, const char **why);  // OK or LOST, latched and sticky, the first cause kept
  unsigned caps;               // e.g. ICD_CAP_OWNER_CLEARS_BM: a dext that clears BM itself on client death
  void (*close)(icd_dev_t *);
};
```

Rules the interface carries, not its comments:

- Every blocking op has a deadline. Expiry, any short transfer, or any out-of-contract reply latches LOST.
- The transport is used from one thread at a time, enforced by an owner check or mutex inside it, and **never from a
  signal handler**.
- Recovery (rescue, watchdog, arming) is **not** in the device vtable. It belongs to the session's owner:
  - for TinyGPU, icudad, which sees every config write and DMA map;
  - for an own dext, the dext itself, which should clear BM before `CompleteDMA` in its client-death path. That is the
    upstream fix, done right, and it is why `caps` exists.

**Is `tinynv_pci.h`'s vtable the right shape?**

- Right: the window duality (`ptr` or functions) and the backend-neutral driver above it.
- Wrong:
  - the `void` writes and quiesce (M5);
  - `transport_dead` and `rescue` as generic ops, when they are TinyGPU session policy;
  - the split-read state shared per connection while it is held per window (L1);
  - mutable `async_val`/`async_have` inside window structs that get copied by value (`mmu.c:242-244` copies
    `d->vram`);
  - no bounds or barriers (M4, M8);
  - the replay helpers taking any `tinynv_pci_t` (L13).

**Sharing one validated protocol with icudad.** Grow `common/tg.*` into the only implementation of the wire, linked
into icudad, libicuda's TinyGPU backend and the bmclear helper:

1. **Tables:** keep `tg_req_check`. Add `tg_resp_check(cmd, req, resp, &tail, &want_fd)`:
   - an error tail of at most `TG_MAX_ERRMSG`, or the stream is broken;
   - MMIO_READ `resp0 == arg1`;
   - MAP_SYSMEM_FD on status 0 with `resp0 >= arg0`, a page multiple, at most a cap, and exactly one fd.

   Move icudad's inline check at `icudad.c:343` into it.
2. **Stream engine:** a `tg_conn` with:
   - `send_all`/`recv_all` with a deadline (`poll`), EINTR retried, SO_NOSIGPIPE on every socket (a library cannot
     ignore SIGPIPE for its host);
   - a `recvmsg` that checks `MSG_CTRUNC`, keeps exactly one fd, sets FD_CLOEXEC at once and closes extras;
   - a sticky `dead` with its first cause.

   Today's `tg_send_all`/`tg_recv_all` (`tg.c:114-132`) have no deadline.
3. **Calls:**
   - `tg_call()` (one request, one reply, checked by the tables);
   - `tg_post()` (MMIO_WRITE chunked at `TG_MAX_PAYLOAD`);
   - a FIFO of in-flight reads, so the split read becomes real pipelining: server.c answers in order.
4. **Backends:**
   - libicuda's TinyGPU backend is a thin `icd_dev_ops` adapter over `tg_conn` pointed at icudad's socket;
   - icudad uses the same `tg_conn` toward server.c and the same tables to validate what libicuda sends it;
   - one libFuzzer target per table and one for the reply parser fed raw byte streams.

---

## Test gaps (behaviour the tests in `libtinynv/test` do not cover)

These are not covered today. The ones marked (red) fail on the macuda code, shown by the probe or by direct reading.

1. `signal_during_round_trip` (red, probe *reentry*): a signal while the client waits on an MMIO_READ or CFG_READ
   reply. The handler path must not write config through the session.
2. `signal_mid_payload`: a signal during a large `tg_wr_block` payload, with the stand-in server reading slowly. No
   request bytes inside the payload, and no hang.
3. `teardown_vs_thread`: atexit, or a SIGTERM handler, while another thread is inside an RPC.
4. `eintr_partial_send` / `eintr_partial_recv`: a SIGALRM without `SA_RESTART` during a multi-call transfer. It must
   complete or latch, and never leave a partial frame.
5. `recvmsg_eintr_or_short`: the MAP_SYSMEM_FD reply interrupted or split.
6. `long_error_message` (red, probe *longmsg*): `resp0` over 255, and over `TG_MAX_ERRMSG`. Aligned, or latched.
7. `mmio_read_len_mismatch`: status 0 with `resp0 != arg1`.
8. `server_wedged` (red): the server takes a request and never answers. Every call returns within its deadline, with a
   line saying so.
9. `bad_dma_replies`: `resp0` of 0, smaller than asked, or not a page multiple; status 0 without an fd; two fds; an fd
   with an error status; an unterminated segment list; more than 32 segments.
10. `mmio_write_over_64mb` (red): the stand-in asserts every MMIO_WRITE is at most 64 MB.
11. `window_bounds`: an access past `m->size`, or a wrapping `off`, is refused client-side.
12. `fork_child_exit` (red): a forked child of a booted process calls `exit()`. Not one request from the child reaches
    the session.
13. `stderr_broken_pipe`: fd 2 is a pipe with no reader and SIGPIPE is at its default. The loss still latches, and the
    rescue still starts.
14. `rescue_latency`: stderr on a regular file. The helper is spawned before any fsync, measured.
15. `sig_ign_inherited`: SIGINT ignored at exec. The driver neither installs a handler for it nor tears down on it.
16. `host_handler_returns`: a previous SIGINT handler that returns. The driver stays consistent, and no thread touches
    the socket afterwards.
17. `handler_reachability`: a static check that everything reachable from the handler is on an async-signal-safe
    allowlist (clang call graph, or `nm` on a handler-only object).
18. `watchdog_slow_teardown_client_gone`: a server still busy with the dead session for more than 10 s. A retry lands
    (M7).
19. `lock_contended_or_symlinked`: the bmclear lock held by a stuck process, or pre-created as a symlink. Bounded, and
    said.
20. `cfg_write_error`: a status-1 reply to CFG_WRITE reaches the caller.
21. `split_read_two_windows` and `split_read_plus_signal`.
22. `reset_after_clean`: FLR after a 'C', then MASTER restored, then kill -9. The watchdog's state is checked.
23. `replay_fuzz`: overflowing `blob_off + len`, huge `npages`, prefix op names, long lines.
24. `sysfs_quiesce_absent` (Linux only): a size-2 read of all ones writes nothing.

---

## Assumptions (for checking)

- server.c handles exactly one client at a time and executes requests strictly in order, as its source shows. The
  ordering arguments (a read-back is a fence; a split read is valued at its send) depend on that.
- On macOS, `posix_spawnattr_t` and `posix_spawn_file_actions_t` are heap objects. The SDK `spawn.h:51-52` declares
  them as `void *`, and their init functions allocate. Taken from Libc's known implementation, not re-read here.
- H3's fix assumes that `posix_spawn` itself allocates nothing in the calling process when its attrs and file actions
  were built in advance. macOS implements it as a direct syscall wrapper over the prepared structures; this was not
  verified by reading Libc for this audit.
- XNU returns a partial count rather than EINTR when a blocking `send`/`recv` is interrupted after some bytes moved,
  so H1's partial frame needs the interruption to fall *between* calls of the loop. That still happens whenever the
  next call blocks with nothing moved.
- I traced H4's reachability only through the zeroing allocators in mmu.c/pt.c and the arena sizes in exec.c with
  their defaults. Modules C and D were not audited.
- Writing PCI_COMMAND = 0 (decode off) under a live server, as in the probe's C1 result, makes the server's later BAR
  accesses complete as Unsupported Requests. What Apple Silicon does with that (all ones, SIGBUS in the server, or an
  SError) was not determined.

## Needs a human security review

- The C1 rewrite decision. Moving all crash-path card access out of the process, to icudad and the launchd helper,
  changes the safety model that macuda proved on the card in step B (in-process latch, then rescue). Confirm the
  icudad path is fault-tested before the in-process path is removed.
- The H2 trade-off: a client that times out and exits ends the session with BM on once a wedged server recovers.
  Decide who clears BM then (icudad) before timeouts are enabled.
- Whether a session may ever be shared across fork (H5). Recommendation: no.

---

## Appendix: the probe behind C1 and H1

Built against a sanitizer build of macuda 523fe40's `libtinynv.a` in a mktemp copy:

```sh
cc -std=c11 -g -O1 -fsanitize=address,undefined -I<libtinynv>/include -I<cuda-shim>/include probe_reentry.c <libtinynv>/build/libtinynv.a -o probe_reentry
```

Run as `probe_reentry reentry|longmsg <short /tmp dir>`, with `TINYNV_WATCHDOG=0`, `TINYNV_EMERGENCY_BM=0` and an outside kill after 8 s. The socket is the probe's own, never the real one.

Output (reentry): `SERVER: CFG_WRITE off 0x4 size 2 val 0 (PCI_COMMAND was 0x407)`, then a hang (killed, 137).
Output (longmsg): the error line, then a hang on the next call (killed, 137).

```c
// Audit probe (not part of either repo). The real pci_tinygpu.c against a stand-in server on a scratch socket.
// Case 1 "reentry": the client is blocked in an MMIO_READ round trip when a signal arrives; the handler calls
//   p.quiesce() on the same session, as quiesce_and_continue does. What PCI_COMMAND write reaches the server?
// Case 2 "longmsg": an error reply whose message is longer than 255 bytes; is the next reply read in step?
#include "tinynv_pci.h"
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#pragma pack(push, 1)
typedef struct { uint8_t cmd; uint32_t dev_id, bar; uint64_t arg0, arg1, arg2; } req_t;
typedef struct { uint8_t status; uint64_t resp0, resp1; } resp_t;
#pragma pack(pop)

static int srv_fd, cli_fd;
static pid_t me;
static tinynv_pci_t p;
static int mode;
static char path[256];

static int rd_all(int fd, void *b, size_t n) { for (size_t o = 0; o < n;) { ssize_t k = recv(fd, (char *)b + o, n - o, 0); if (k <= 0) return -1; o += k; } return 0; }
static void wr_all(int fd, const void *b, size_t n) { for (size_t o = 0; o < n;) { ssize_t k = send(fd, (const char *)b + o, n - o, 0); if (k <= 0) return; o += k; } }
static void reply(int fd, uint8_t st, uint64_t r0, uint64_t r1) { resp_t r = {st, r0, r1}; wr_all(fd, &r, sizeof r); }

static void *server(void *arg) {
  (void)arg;
  int c = accept(srv_fd, NULL, NULL);
  req_t q;
  uint16_t pcicmd = 0x0407;
  int pending_mmio = 0;
  while (rd_all(c, &q, sizeof q) == 0) {
    if (q.cmd == 7) { char *b = malloc(q.arg1); rd_all(c, b, q.arg1); free(b); continue; }   // posted write
    if (q.cmd == 1) { reply(c, 0, 0x1000, 16 << 20); continue; }                             // MAP_BAR
    if (q.cmd == 6 && mode == 1 && !pending_mmio) {                                          // the MMIO_READ in flight
      pending_mmio = 1;
      kill(me, SIGUSR1);           // the "crash" lands while the client waits for this reply
      usleep(200 * 1000);          // the handler has sent its CFG_READ by now
      reply(c, 0, q.arg1, 0);      // the MMIO reply, as server.c sends it: resp0 = arg1 = 4
      uint32_t v = 0xdeadbeef; wr_all(c, &v, 4);
      continue;
    }
    if (q.cmd == 6) { reply(c, 0, q.arg1, 0); uint32_t v = 0x12345678; wr_all(c, &v, 4); continue; }
    if (q.cmd == 3) {
      if (mode == 2 && q.arg0 == 0x40) {   // an error with a 300-byte message
        char m[300]; memset(m, 'x', sizeof m);
        reply(c, 1, sizeof m, 0); wr_all(c, m, sizeof m); continue;
      }
      reply(c, 0, q.arg0 == 4 ? pcicmd : 0x10de, 0); continue;
    }
    if (q.cmd == 4) {
      fprintf(stderr, "SERVER: CFG_WRITE off %#llx size %llu val %#llx (PCI_COMMAND was %#x)\n",
              (unsigned long long)q.arg0, (unsigned long long)q.arg1, (unsigned long long)q.arg2, pcicmd);
      if (q.arg0 == 4) pcicmd = (uint16_t)q.arg2;
      reply(c, 0, 0, 0); continue;
    }
    reply(c, 1, 0, 0);
  }
  close(c);
  return NULL;
}

static void on_usr1(int s) { (void)s; fprintf(stderr, "HANDLER: quiesce on the live session\n"); p.quiesce(&p); }

int main(int argc, char **argv) {
  mode = argc > 1 && !strcmp(argv[1], "longmsg") ? 2 : 1;
  me = getpid();
  snprintf(path, sizeof path, "%s/probe.sock", argc > 2 ? argv[2] : ".");
  unlink(path);
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
  srv_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (bind(srv_fd, (struct sockaddr *)&a, sizeof a) || listen(srv_fd, 1)) { perror("bind"); return 2; }
  pthread_t th; pthread_create(&th, NULL, server, NULL);
  if (tinynv_pci_open_tinygpu(path, &p)) { fprintf(stderr, "open: %s\n", tinynv_last_error()); return 2; }
  tinynv_mmio_t m;
  if (p.bar_map(&p, 0, 0, 0, &m)) { fprintf(stderr, "map: %s\n", tinynv_last_error()); return 2; }
  if (mode == 1) {
    struct sigaction sa = {0}; sa.sa_handler = on_usr1; sigemptyset(&sa.sa_mask);   // sa_flags 0, as tinynv.c
    sigaction(SIGUSR1, &sa, NULL);
    uint32_t v = nv_rd32(&m, 0x0);
    fprintf(stderr, "MAIN: the interrupted read returned %#x (%s)\n", v, tinynv_last_error());
    uint32_t c = p.cfg_read(&p, 4, 2);
    fprintf(stderr, "MAIN: next PCI_COMMAND read returned %#x (true value now on the server's side, see SERVER line)\n", c);
  } else {
    uint32_t e = p.cfg_read(&p, 0x40, 4);
    fprintf(stderr, "MAIN: errored read -> %#x (%s)\n", e, tinynv_last_error());
    uint32_t vid = p.cfg_read(&p, 0, 2);
    fprintf(stderr, "MAIN: vendor id read -> %#x (want 0x10de)\n", vid);
    uint32_t cmd = p.cfg_read(&p, 4, 2);
    fprintf(stderr, "MAIN: PCI_COMMAND read -> %#x (want 0x407); transport_dead=%d\n", cmd, p.transport_dead(&p));
  }
  return 0;
}
```
