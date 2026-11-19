# Phase 1a step 2(a): what the owner-side icudad costs (mock only)

**Result:** pipelining is back. robench's pipelined read costs **+22.7 µs over direct** at p50 (phase 0: +18.1 µs;
the serial icudad of f9f761c: +182.5 µs), and a batch of 16 pipelined 4-byte reads is within a few µs of phase 0
(table 3). Bulk reads, 4 KB reads and MAP_SYSMEM_FD are at phase 0's level. **The 10-20% target is not met for small synchronous calls and small writes.**
A synchronous CFG_READ or 4-byte MMIO_READ adds about +1 to +3 µs more than phase 0 did (+20 to +50% of phase 0's
added latency), and a 1 MB write with a read fence adds about +12 µs (+19%). The cause is the two-thread design. A
synchronous call costs icudad 7 to 8 system calls; phase 0 needs 4. The extra calls are two kqueue waits, one per
thread, which phase 0 avoided by blocking in recv, and the engine's O_NONBLOCK tripwire (fcntl) on each send.

Machine: Apple M3 Max, macOS 15.5, under the normal desktop load of other sessions, so the numbers are noisy. Mock
only (`mock_tg`), with no card. Each binary is measured against the same mock binary. Medians are taken over
interleaved runs.

## tgbench (`./build/tgbench BUILD_DIR 0.25`), median of 5 interleaved runs per binary

"added" is via-icudad minus direct, at p50. The p99 column is the added latency at p99.

| op | phase 0 added p50 | this branch added p50 | difference | phase 0 added p99 | this branch added p99 |
|---|---:|---:|---:|---:|---:|
| CFG_READ (sync) | +4.5 µs | +5.7 µs | +1.2 µs (+27%) | +7.9 µs | +10.1 µs |
| MMIO_READ 4 B (sync) | +5.8 µs | +8.9 µs | +3.1 µs (+53%) | +8.4 µs | +10.0 µs |
| 16 posted MMIO_WRITE 4 B + 1 read | +5.7 µs | +8.7 µs | +3.0 µs (+53%) | +8.9 µs | +10.9 µs |
| MMIO_WRITE 4 KB + read fence | +7.0 µs | +9.2 µs | +2.2 µs (+31%) | +9.2 µs | +10.9 µs |
| MMIO_READ 4 KB | +7.7 µs | +8.0 µs | +0.3 µs (+4%) | +9.5 µs | +10.8 µs |
| MMIO_WRITE 1 MB + read fence | +61.3 µs | +72.9 µs | +11.6 µs (+19%) | +69.2 µs | +75.7 µs |
| MMIO_READ 1 MB | +55.3 µs | +55.7 µs | +0.4 µs (+1%) | +54.3 µs | +56.4 µs |
| MAP_SYSMEM_FD 64 KB | +14.2 µs | +12.8 µs | -1.4 µs | +25.2 µs | +24.9 µs |

## robench (`--readonly`, `R=3 N=3000`), median of 3 runs; phase 0, f9f761c (serial) and this branch

| op | q | direct | phase 0 | f9f761c serial | this branch |
|---|---|---:|---:|---:|---:|
| cfg_read_sync | p50 | 4.17 | 9.46 | 14.71 | 10.08 |
| cfg_read_sync | p99 | 13.83 | 38.42 | 40.29 | 32.33 |
| mmio_read_sync | p50 | 5.17 | 12.75 | 17.67 | 15.17 |
| mmio_read_sync | p99 | 13.33 | 31.71 | 34.71 | 32.50 |
| mmio_read_pipelined | p50 | 24.88 | 42.96 | 207.38 | 47.62 |
| mmio_read_pipelined | p99 | 69.50 | 68.96 | 332.62 | 72.96 |

## 16 pipelined reads, and 16 posted writes plus a read, per batch (µs, p50, 3 interleaved rounds)

| binary | 16 pipelined MMIO_READ 4 B | 16 posted MMIO_WRITE 4 B + 1 read | a sync CFG_READ next to a direct one |
|---|---:|---:|---:|
| phase 0 | 38.8 to 42.5 | 32.0 to 36.0 | 9.3 to 9.8 |
| f9f761c serial | 211 to 223 | 42 to 58 | 12.9 to 13.5 |
| this branch | 41.2 to 45.6 | 36.0 to 37.1 | 10.0 to 10.7 |

## How the pipeline is built (icudad/icudad.c header, THE PIPELINE)

The request side and the reply side are separate threads. Each owns one half of the `tg_conn` engine. Answered
requests and small posted writes from one client read are sent upstream as one batch (`tg_send_batch`). Replies that
are already whole in the socket are taken in one receive (`tg_take_ready`) and sent to the client in one send.
Correctness came before speed. These owntest cases cover it:

- `pipe_order`: eight requests a round, 40 rounds, two unknown commands each round, every reply in order.
- `pipe_eof_next`: a client that leaves with 64 reads owed. The next client gets only its own replies.
- `pipe_half_close`: all replies owed to a half-closed client still reach it.
- `pipe_drain_clear`: 96 reads of 128 KB owed at the end are drained before the clear.

**Engine additions** (`common/tg_conn.{h,c}`). All three are new functions, and no existing function's behaviour
changed. conntest passes all its checks, including main's tg_conn_set_stop cases (`tg_send_batch` sends through
tx_some, so the stop check before every send covers it). `make test-tsan` also runs owntest's pipeline, teardown and
signal cases against an icudad built with ThreadSanitizer.

- `tg_send_batch`: up to TG_BATCH_N requests, at most TG_BATCH_MAX bytes, in one send. Each is checked by
  tg_req_check, and owed entries are queued before the send. A cut leaves the same latches as tg_call (LATE on a
  boundary, DESYNC mid-message).
- `tg_take_reply`: takes the reply to the owed head that a waiting tg_call would have taken.
- `tg_take_ready`: replies already whole in the socket, in one MSG_PEEK plus one exact read. It never takes the
  session's first reply, a MAP_SYSMEM_FD, or a reply that is out of contract.

## What was tried and dropped

- Spinning before the wait helped back-to-back traffic only and burned a core. It was dropped.
- Leaving out the fcntl tripwire on sends gained less than the noise in an experimental build, so it was kept.
- Taking a lone synchronous 4-byte MMIO_READ through the burst path gained nothing.

The remaining gap for small synchronous calls needs one of two things. One is a single-threaded event loop, which
puts back the serial coupling between the client side and the upstream side. The other is an engine-level buffered
receive, which changes the engine's framing contract. Both are left for a human decision.
