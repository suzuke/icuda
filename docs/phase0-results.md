# Phase 0: what the icudad hop costs (mock only)

**Result:** on the mock, icudad adds about **5.5 µs at p50 (+12 to +15 µs at p99 in the 3× run; up to +23 µs in a 1× run) to each synchronous round trip**:
CFG_READ, 4-byte MMIO_READ, a 4 KB read, or a 4 KB write followed by a read. That roughly doubles a direct round
trip on this machine. Posted writes stay pipelined: a burst of 16 posted writes plus one read costs about 10 µs more
in total, not 17 × 5.5 µs. Bulk data pays for a second copy, about 60 µs per MB.

## Method

- `make bench` runs `build/tgbench build [scale]`. It starts two instances of `build/mock_tg`, one reached directly
  and one through `build/icudad`, each on a socket in a fresh `/tmp/icuda-p0.XXXXXX` directory. Then it runs every op
  on both paths in alternation (direct, proxied, then proxied, direct, …), so drift in clock or load hits both paths
  equally. Each op gets a warm-up before timing.
- Time is client wall time (`CLOCK_UPTIME_RAW`) from the first byte sent to the last byte received. A posted write
  has no reply, so the write rows end with a 4-byte read that acts as a fence.
- The client follows macuda's `pci_tinygpu.c`: the header and the payload go in separate sends. An fd reply is one
  `recvmsg` that must return 17 bytes.
- MAP_SYSMEM_FD is checked outside the timed span. The client mmaps the fd, writes through it, reads the bytes back
  with SYSMEM_READ and compares them.
- Socket buffers: like the real client and server, every end asks for 64 MB. On the bench's direct client socket,
  `getsockopt` reads back 8 MB for both buffers (`kern.ipc.maxsockbuf` = 8388608). The other ends make the same call
  but were not read back.
- Machine: Mac15,9 (Apple M3 Max, 16 cores), macOS 15.5 (24F74). The machine's load was not measured, and no card was
  used.

## Numbers

`build/tgbench build 3` (3× the default iteration counts). A `make bench` run at 1× gave the same
added p50 within 0.5 µs for CFG_READ, MMIO_READ 4 B and MMIO_READ 4 KB. It gave +9.0 µs for the 4 KB write with a fence
(5.7 µs here) and +11.7 µs for the burst (10.4 µs here). Its p99s were noisier, for example +22.8 µs for CFG_READ.

| op | n | direct p50 / p99 / max (µs) | via icudad p50 / p99 / max (µs) | added p50 | added p99 |
|---|---:|---:|---:|---:|---:|
| CFG_READ (sync) | 60000 | 4.8 / 12.6 / 63.0 | 10.1 / 24.5 / 83.4 | +5.3 µs (+110%) | +11.9 µs (+94%) |
| MMIO_READ 4 B (sync) | 60000 | 5.9 / 14.2 / 218.5 | 11.6 / 27.2 / 835.1 | +5.7 µs (+97%) | +13.0 µs (+92%) |
| 16 posted MMIO_WRITE 4 B + 1 read | 15000 | 19.8 / 44.6 / 78.5 | 30.2 / 42.5 / 93.2 | +10.4 µs (+52%) | −2.1 µs (−5%) |
| MMIO_WRITE 4 KB + read fence | 15000 | 6.1 / 14.6 / 73.2 | 11.8 / 26.9 / 117.2 | +5.7 µs (+94%) | +12.2 µs (+84%) |
| MMIO_READ 4 KB | 15000 | 5.2 / 16.3 / 91.5 | 10.9 / 30.9 / 94.0 | +5.7 µs (+110%) | +14.6 µs (+90%) |
| MMIO_WRITE 1 MB + read fence | 900 | 82.8 / 154.3 / 747.0 | 145.9 / 247.2 / 671.0 | +63.1 µs (+76%) | +92.9 µs (+60%) |
| MMIO_READ 1 MB | 900 | 55.2 / 150.2 / 323.7 | 112.7 / 266.9 / 474.7 | +57.5 µs (+104%) | +116.7 µs (+78%) |
| MAP_SYSMEM_FD 64 KB | 100 | 15.7 / 25.3 / 26.0 | 32.0 / 53.9 / 55.9 | +16.2 µs (+103%) | +28.6 µs (+113%) |

The max column is a single sample and is sensitive to scheduling, so judge by p50 and p99.

## Ops per decoded token in macuda

These counts come from macuda's `TINYNV_RPC_STATS=1` "rpc after boot" counters in `logs/shim-simple-20261118-*.log`.
That is three pairs of llama runs, each pair decoding 16 and 80 tokens. The difference within a pair (64 tokens)
removes the fixed load and prefill cost:

- posted MMIO_WRITE: 39453 → 42269 in all three pairs, so **44 per token**;
- async (split) MMIO_READ: 621 → 1005, so **6 per token**;
- synchronous MMIO_READ: +54, +342 and +1143 in the three pairs, so **about 1 to 18 per token**. These are
  polling loops, and the count depends on how long the card takes.

Those runs decoded at about 62 tok/s, or 16 ms per token. Charging every answered op the full +5.5 µs and each posted
write about 0.65 µs (10.4 µs per 16-write burst) gives an estimate of **roughly 70–160 µs per token, about 0.4–1%**.
That is an upper-bound style estimate. It assumes every async read is waited on and that the hop overlaps nothing.

## Caveats

- **These numbers measure the proxy hop only.** The mock answers from memory in a few µs, while the real server
  goes through IOKit and the card. The relative figures (+100%) therefore overstate the cost against real round
  trips, which are much slower. A polling read that waits on the card pays the hop once per poll, not once per
  wait. The go / no-go decision needs the next step: the read-only measurement against the real server.
- The mock follows tinygrad's `serve.py` for PROBE, MAP_SYSMEM, SYSMEM_READ/WRITE and PING. The real `server.c`
  rejects these with status 1 and does **not** consume PROBE's payload. SYSMEM_READ is only a test convenience here.
  macuda never sends any of them.
- A client that dies in the middle of an MMIO_WRITE payload has already put that header upstream, so icudad
  completes the write with zeros to keep the stream framed. (`server.c` would write stale buffer bytes in the same
  place.) On a card, that writes zeros into a BAR. Phase 1 should quiesce before or instead of that write, or hold
  small writes until they are whole. Today icudad holds only the header.
- The design is two threads, one blocking reader per direction. When a client leaves, icudad waits for and drops the
  replies still owed to it, and closes any orphaned fd, before it accepts the next client.
- `make test` (`build/tgtest`, 159 checks) covers byte identity on every op, queueing, killed clients, the path
  guard, headers split across reads, and upstream death. It passed 30 runs out of 30 in a row. Mutations to fd
  passing, header holding, padding, owed-reply draining, reply-header reassembly and send ordering each fail named
  checks. Client reads time out after 5 s, and the whole run after 120 s.
- A client that half-closes (shuts down its write side, then waits for replies) loses the replies still in flight
  through icudad, because icudad treats end of file as the client leaving. `server.c` would have sent those replies
  before it read the end of file.
