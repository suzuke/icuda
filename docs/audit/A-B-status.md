# Audit A + B: Fix Status in iCuda

Checked against the iCuda codebase on 2026-11-25 at `b85ca96`. The original audit is in
[A-B-transport-teardown.md](A-B-transport-teardown.md), written against macuda 523fe40.
The findings were handled on 2026-11-19 and 2026-11-20, when the transport and the teardown were rewritten (red tests
first, then the new engine, each step through a verifier). M8 is the exception: its interface half landed, but no
driver call site uses it. This file re-checks that work against `b85ca96` and collects it in one place.
A fresh-context verifier attacked the critical and every high row on 2026-11-25 and checked the citations of the
medium rows; the notes on H2, M6 and M7 come from that check.

Every `path:line` below is in this tree. The commits are the related ones in this tree's history. Tests are named as
existing coverage; none were run for this check, except H2's `connect()` part, closed 2026-12-01 with `test/tgtest.c`
part N run.

## Summary

| Severity | Total | Fixed | Not applicable | Open | Unverified |
|---|---|---|---|---|---|
| Critical | 1 | 1 | 0 | 0 | 0 |
| High | 5 | 5 | 0 | 0 | 0 |
| Medium | 8 | 6 | 1 | 1 | 0 |
| Low | 17 | — | — | — | — |

Lows were not checked individually; they are addressed as files are touched.

High's one unverified, H2's `connect()` part, was closed on 2026-12-01: icudad's `connect()` to the server cannot wait
on macOS, and `test/tgtest.c` part N now checks it on every `make test` (the H2 row has the evidence). M6 counts as fixed with one sub-item partial (outcome safe).

## Critical

| ID | Finding | Status | Evidence |
|---|---|---|---|
| C1 | Teardown talks on the session socket with no exclusion against an RPC in flight | **FIXED** | The handler touches no socket: `libicuda/src/crash_handler.c:16-27` stores `icd_crashed`, writes one preformatted line to fd 2, and `_exit`s. That store is tg_conn's stop flag (`libicuda/src/pci_tinygpu.c:286`), read before every `send(2)` (`common/tg_conn.c:152`). The exit teardown runs only in the opener and never after a crash (`libicuda/src/icd_core.c:380-391`), and takes the driver lock with a bounded wait (`libicuda/src/drv/tinynv.c:128-141`). Every transport op holds the session lock (`libicuda/src/pci_tinygpu.c:113-120`, `:199-204`). A handler that re-enters on the thread inside the transport gets `ICD_EBUSY` (`libicuda/src/icd_core.c:161-168`, `:176-179`), with two narrow exceptions: between `pthread_mutex_lock` returning and the holder store (`:165-166`), and between the holder clear and the unlock (`:170-171`). A host's own signal handler that calls the transport in either window deadlocks on the lock (a hang, not a desync). libicuda's handler never calls the transport, so C1 is not affected. icudad forwards only whole client messages (`icudad/icudad.c:886-897`) and drops a cut one (`:902-906`). On any client end it drains and clears bus mastering on its own stream (`:1545`, `:1221-1229`, `:953-979`). The other exit hooks make no session op: the recorder's returns in a foreign or crashed process and otherwise only finishes its trace file (`libicuda/src/pci_record.c:302-306`); the shim's prints stats (`shim/cudart/cudart.c:38-44`). Commits `8de83bd`, `7e95094`, `c64f184`, `191642d`, `ffc3db5` (thread-safe transport, crash stops sends on every thread), `c96610e`. Tests: `test/conntest.c` (reentry, two_threads, send_stall); `libicuda/test/xporttest.c` (sig_rt_term, sig_rt_segv, sig_rt_thread, sig_mid_payload, sig_writer_other, threads, teardown_thread, reenter). |

## High

| ID | Finding | Status | Evidence |
|---|---|---|---|
| H1 | A broken stream is not latched; replies are misattributed | **FIXED** | EINTR is retried on send, receive and poll (`common/tg_conn.c:155`, `:259`, `:131`). A send cut at its deadline latches LATE or DESYNC (`:212-221`), and so does a reply cut at its deadline (`:272-278`). Every reply goes through `tg_resp_check` (`common/tg.h:96-146`). An error message is accepted up to `TG_MAX_ERRMSG`, and only on the session's first request (`:100-102`, `:111`). MMIO_READ needs `resp0 == arg1` (`:139`). A reply that breaks the framing latches BROKEN (`common/tg_conn.c:356-362`). A tail longer than the caller's buffer is read to the end, not left on the socket (`:373-384`). The fd count must be exact (`:389-394`). Commits `8de83bd`, `7e95094`, `06b55a2`. Tests: `test/conntest.c` (long_error, huge_error, bad_status, mmio_len, unsolicited, short, fd_missing, fd_extra); `libicuda/test/xporttest.c` (long_error_300, long_error_5000, mmio_len, eintr, dma_split, dma_eintr). |
| H2 | No wait on the server is bounded | **FIXED** | Send, receive, drain and clear waits all have deadlines. Every libicuda op has one: `timeout_ms` plus 50 ms per MB (`libicuda/src/pci_tinygpu.c:28-30`). libicuda's connect is non-blocking and bounded (`:251-273`). The engine polls against that deadline (`common/tg_conn.c:121-134`), and a missed deadline latches (`:217-221`, `:272-278`). icudad's upstream calls take `g_up_ms` (`icudad/icudad.c:693`, `:725`, `:744`). The trade-off is settled: icudad never closes a wedged upstream. While the stream is drainable it retries the drain and the clear with backoff; when it is not, it holds the upstream open and waits for an operator (`icudad/icudad.c:1181-1218`, the no-retry branch at `:1188-1193`). `tg_send_all`/`tg_recv_all` (`common/tg.c:153-171`) have no deadline, but only `common/tgc.c` calls them, and only bench and test targets link it (`Makefile:150-294`). **icudad's `connect()` to the server cannot wait (checked 2026-12-01).** `up_connect` (`icudad/icudad.c:287`) uses `tg_connect`/`tg_connect_unguarded`, a blocking `connect()` (`common/tg.c:123`), and the recycle's `tg_connect_try` (`icudad/icudad.c:1097`, `common/tg.c:105`) is one too. On macOS an AF_UNIX `connect()` does not wait for `accept`: it returns connected while queued, and with the listen queue full it fails with ECONNREFUSED at once (`man 2 listen`: "the client may receive an error with an indication of ECONNREFUSED"). Measured on macOS 15.5 (Darwin 24.5.0, `kern.ipc.somaxconn` 128) with the listener's process stopped: backlog 1 gave 1 connected then 49 refused, backlog 128 gave 128 then 272 refused, slowest call under 0.1 ms. The reconnect loop (`icudad/icudad.c:1129-1139`) therefore checks `ICUDAD_RECONNECT_MS` between calls that each return at once. A server that accepts slowly or never moves the wait to the first exchange on the new connection, and that is bounded: every new session is confirmed with a clear whose first read has `ICUDAD_CONFIRM_MS` (`icudad/icudad.c:1073`, after a recycle `:1144`, at start with `--confirm-start` `:1488`), and a miss takes the `wedged()` path; without `--confirm-start` the first client's calls have `g_up_ms`. Not covered: a socket path on a filesystem whose lookup hangs (the server's socket is in the local temporary directory). Test: `test/tgtest.c` part N (`:1009`) fills a never-accepting backlog and checks `tg_connect_try`, `tg_connect` and `tg_connect_unguarded` are refused in under 500 ms. Commits `7e95094`, `c96610e`. Tests: `test/conntest.c` (stall, send_stall, send_nothing); `libicuda/test/xporttest.c` (wedged, slow_bulk, waits_behind); `test/owntest.c`. |
| H3 | Calls that are not async-signal-safe are reachable from the crash handler | **FIXED** | The handler is alone in its unit and reaches only `poll`, `write` and `_exit` (`libicuda/src/crash_handler.c:16-27`). Its lines are formatted at install, not at the signal (`libicuda/src/crash.c:47-50`). macuda's `quiesce_and_continue`, rescue and dump-on-signal path are not called from any handler. `tinynv_dump_host_writes` (`libicuda/src/drv/tinynv.c:217`) is still defined but has no caller. Commit `191642d`. Test: `libicuda/test/handler_reach.sh` (call graph, symbols, indirect branches, `write` to fd 2 only). |
| H4 | MMIO_WRITE not capped at server.c's 64 MB buffer | **FIXED** | `tg_mmio_write` sends chunks of at most `TG_MAX_PAYLOAD` and checks each one first (`common/tg_conn.c:517-540`). `tg_mmio_read` chunks the same way (`:542-559`). icudad refuses any request over 64 MB (`common/tg.h:50`, via `icudad/icudad.c:864-878`), and it forwards large writes through the chunking call (`icudad/icudad.c:744`). Commits `7e95094`, `06b55a2`. Tests: `test/conntest.c` (write_64mb, write_refused); `libicuda/test/xporttest.c` (write_64mb). |
| H5 | A forked child that calls `exit()` tears down the parent's session | **FIXED** | Each op compares the process generation (`libicuda/include/icuda_pci.h:138-144`). Each TinyGPU op also compares `getpid()` with the opener (`libicuda/src/pci_tinygpu.c:55`). The atfork child handler closes the child's copy of the session fds and drops the crash handlers (`libicuda/src/icd_core.c:101-109`, `libicuda/src/crash.c:72-75`). The exit teardown returns at once in a foreign process (`libicuda/src/icd_core.c:384`). Commits `191642d`, `f4c7b51` (pid check on every TinyGPU op), `7955090` (fork gate inside `icd_lock`). Tests: `libicuda/test/xporttest.c` (fork_child, fork_pid, fork_locks_replay, fork_locks_null). |

## Medium

| ID | Finding | Status | Evidence |
|---|---|---|---|
| M1 | The emergency clear starts after two synced log lines | **FIXED** | No clear runs in the process any more; the session's end triggers it. `icd_latch` shuts the socket down (`libicuda/src/pci_tinygpu.c:205-208`) before it logs or fsyncs (`libicuda/src/icd_core.c:193`, then `:194-197`). For a lost window or card, `lost.c` quiesces before it logs (`libicuda/src/lost.c:34-37`). icudad's log line is one `write`, with no fsync (`icudad/icudad.c:171-181`). Commits `191642d`, `c96610e`. Test: `libicuda/test/xporttest.c` (disconnect_first: the peer sees EOF before the log attempt gives up). |
| M2 | SIGPIPE from stderr kills the client before quiesce | **FIXED** | `icd_say` blocks SIGPIPE around its write and consumes a SIGPIPE its own write raised (`libicuda/src/icd_core.c:47-65`). The exit teardown runs with SIGPIPE blocked (`:386-389`). The crash handler masks every signal (`libicuda/src/crash.c:54`) and only `write`s if fd 2 polls writable. The driver still has plain `fprintf(stderr)` outside the teardown (`libicuda/src/drv/tinynv.c:269`, `:283`). A SIGPIPE there kills the process, the session ends, and icudad clears. Commit `191642d`. Tests: `libicuda/test/xporttest.c` (broken_stderr, broken_stderr_sig); `test/conntest.c` (sigpipe). |
| M3 | The MAP_SYSMEM_FD reply is trusted | **FIXED** | `resp0` must equal server.c's rounding of the size asked for (`common/tg.h:122-126`). `MSG_CTRUNC`, a missing fd and extra fds are refused (`common/tg_conn.c:389-394`). Extras are closed (`:241`). Every received fd gets FD_CLOEXEC on arrival (`:238-239`). An fd on an error reply is closed (`:395-396`). libicuda checks the fd's size against `resp0` (`libicuda/src/pci_tinygpu.c:143-147`) and checks `calloc` (`:152-153`). The segment walk is bounded by 32 and by the mapping (`:158`). Unaligned or wrapping segments and short coverage are refused (`:161-170`). Commits `7e95094`, `191642d`. Tests: `test/conntest.c` (fd_ok, fd_split, fd_extra, fd_on_error, dma_size); `libicuda/test/xporttest.c` (dma_nofd, dma_twofd, dma_fderr, dma_short, dma_segs33, dma_unterm, dma_unaligned). |
| M4 | Writes outside a window fail silently | **FIXED** | The window check is overflow-safe (`libicuda/include/icuda_pci.h:200-208`). A window opened past its BAR is refused (`libicuda/src/icd_core.c:264-283`), and so is a sub-window outside its parent (`:284-297`). An access outside or misaligned latches MISUSE with nothing sent (`:217-223`). Commit `191642d`. Tests: `libicuda/test/xporttest.c` (window_past, window_wrap, null_rules); `test/conntest.c` (write_refused). |
| M5 | Results are discarded (void cfg_write, wr32, quiesce) | **FIXED** | Every op returns a status (`libicuda/include/icuda_pci.h:95-112`). `icd_quiesce` returns `ICD_BM_OFF` or `ICD_BM_UNKNOWN`, from a read-back (`libicuda/src/icd_core.c:318-333`). The driver checks config writes (`libicuda/src/bringup/dev.c:30-35`) and every MMIO wrapper's status (`libicuda/src/drv/nv_io.h:15-32`, `libicuda/src/drv/err.c:57-63`). It frees the GSP queues and falcon images only when the quiesce reads OFF (`libicuda/src/exec/gpu.c:149-154`). The exec's own DMA is freed before that quiesce (`libicuda/src/drv/tinynv.c:189`, then `:192`); that is D-H4, tracked in the D audit. Commits `191642d`, `e250f22`. Tests: `libicuda/test/xporttest.c` (cfg_write_error, quiesce_ok); `libicuda/test/drv/test_xport_fail.c`. |
| M6 | Signal dispositions (over SIG_IGN, chains to a host handler, empty mask, no alternate stack) | **FIXED (one sub-item partial, outcome safe)** | Installs only over `SIG_DFL`, so SIG_IGN and host handlers stay as they were (`libicuda/src/crash.c:45`). Masks every signal and sets `SA_ONSTACK \| SA_RESETHAND` (`:54-55`). The handler `_exit`s and never chains (`libicuda/src/crash_handler.c:26`). An alternate stack is set up (`libicuda/src/crash.c:30-38`), but only for the thread that installs. A stack overflow on another thread still never reaches the handler, so the audit's "no alternate stack" sub-item stays open for every other thread. The outcome is safe: the kernel kills the process, the session ends, and icudad clears bus mastering. Commit `191642d`. Tests: `libicuda/test/xporttest.c` (sig_ign, host_handler); `libicuda/test/drv/test_crash_gate.c`. |
| M7 | The watchdog's client-gone clear is tried once | **NOT APPLICABLE** | macuda's `tinynv_bmclear --watch` was not ported (`libicuda/docs/port-status.md:111`). icudad replaced it. On a client's end, `teardown()` runs (`icudad/icudad.c:1545`). If that clear fails, `wedged()` keeps the upstream open and refuses new clients (`icudad/icudad.c:1181-1218`). Two cases. (a) The audit's trigger, a server still busy with the dead session, leaves the stream drainable. icudad then retries the drain and the clear with backoff, capped at `g_retry_max_ms` between tries, with no limit on the number of tries. (b) When the stream is broken and cannot be drained, icudad tries no clear at all. It holds the upstream open, logs "still WEDGED" at each backoff, and waits for an operator (`:1186`, `:1188-1193`). On a stop signal it logs once and keeps holding (`:1157-1164`). The operator's clear is `icuda-bmclear`, the tool icudad names on its upstream-lost path (`:277-281`). (b) is a different case from M7, listed here so it is not missed. The clear after icudad's own death (supervisor and `icuda-bmclear`, `icudad/supervise.c:187-219`) is a different path and outside this finding. Commits `c96610e`, `0e9c8a6`. Tests: `test/owntest.c`, `test/bmclear-test.sh`. |
| M8 | No ordering barrier on the mapped-pointer path | **OPEN** | `icd_wmb` exists (`libicuda/include/icuda_pci.h:185-196`), but nothing in the driver calls it; the only caller is `libicuda/test/xporttest.c:1042`. The doorbell write (`libicuda/src/exec/submit.c:333`) has no barrier before it, and neither does the mapped store path (`libicuda/include/icuda_pci.h:217-222`). It is latent: the TinyGPU backend never maps a BAR (`libicuda/src/pci_tinygpu.c:122-128`), so every access goes through the socket. It goes live with the first backend that maps device memory (roadmap D0). |

## Open and unverified items

1. **M8 (OPEN, latent).** To close: call `icd_wmb` between the last host-memory store and every doorbell or GP_PUT
   store (`libicuda/src/exec/submit.c:333` first). Then test it on the null device's mapped path with a
   fence-counting check. The code fix needs no card. Showing that the barrier is enough needs a card behind a backend
   that maps device BARs, and no backend does today.
2. **H2, icudad's `connect()` (closed 2026-12-01).** It cannot wait on macOS: a full backlog is ECONNREFUSED at once,
   and a queued but unaccepted connect returns connected, after which `ICUDAD_CONFIRM_MS` bounds the first read. Evidence
   and the pinning test (`test/tgtest.c` part N) are in the H2 row. No code change was needed.
3. **M6, the alternate stack on other threads (partial, outcome safe).** `libicuda/src/crash.c:30-38` covers only the
   installing thread. To close: give each thread its own alternate stack, or accept that a worker's stack overflow
   ends the process without the handler line. Either way the session ends and icudad clears. No card needed.

### Assumptions

- The peer is icudad. C1, M1, M2 and M6 are safe only because icudad, not this process, clears bus mastering. That
  rests on `tg_is_real_socket` (`common/tg.c:44-57`, used at `libicuda/src/pci_tinygpu.c:239`). It recognises only
  `tinygpu.sock` under `${TMPDIR}` and under `DARWIN_USER_TEMP_DIR`, compared by path and by dev and inode. A server on
  any other path, or behind another proxy, is outside the check.
- There is no peer identity check: no `LOCAL_PEERPID` or `LOCAL_PEERCRED` (`libicuda/docs/transport.md:131` says the
  same).

### "Needs a human security review" in the audit

1. **C1 rewrite (crash-path card access moved out of the process).** Done in code: the in-process rescue, watchdog and
   SIGTERM/atexit quiesce chain are deleted (`libicuda/docs/port-status.md:111`). The audit asked for the icudad path
   to be fault-tested on the card first. `docs/roadmap.md` records card fault stages 1 and 2 as passed on 2026-11-20
   (row 1a, `:59`). It records stage 3 (icudad SIGKILLed mid-decode) as run twice with no panic, one accepted DART
   event, and a pass only under a reading rule that `test/card/kill-client.sh` does not encode (`:15`, `:19`).
   These are recorded results; the logs are outside the repo and were not re-checked here.
2. **H2 trade-off (who clears after a timeout).** Decided: icudad does. A timeout never closes the upstream
   (`docs/design.zh-TW.md:89-91`). In code, `wedged()` holds it open and retries (`icudad/icudad.c:1181-1218`).
   Covered on mocks only: a stuck server is listed as not card-tested (`docs/roadmap.md:15`).
3. **Sessions across fork (H5).** Decided: no (`docs/design.zh-TW.md:92`). In code, a forked child gets `ICD_EFORK`
   and its fds are closed (see H5). A child made without the atfork handlers keeps its copy of the fd. It cannot
   send, but it holds the session open (`libicuda/docs/transport.md:120`, "Known limits").
