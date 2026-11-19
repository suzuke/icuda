# Phase 0: what the icudad hop costs (mock only)

**Result:** on the mock, icudad adds about **+5.5 µs at p50, and +12 to +15 µs at p99, to each synchronous round
trip**. That covers CFG_READ, a 4-byte MMIO_READ and a 4 KB read; a 4 KB write followed by a read adds about +7 µs.
This roughly doubles a direct round trip on this machine. Posted writes stay pipelined: a burst of 16 posted writes
plus one read costs about +7 µs in total, not 17 × 5.5 µs. Bulk data pays for a second copy, about +55 µs per MB read
and +70 µs per MB written.

## The forwarding rule

**A request goes upstream only once it has arrived at icudad whole, header and entire payload.** A message still
arriving is held in icudad. If its client dies first, the partial message is dropped, and not one byte of it reaches
the server, so the stream stays framed without padding.

- **The limit** is server.c's `BULK_BUF_SIZE`, 64 MB (`server.c:40`). Its MMIO_WRITE `recvall`s into that buffer
  without a bound check, and macuda's `tg_wr_block` does not chunk (`pci_tinygpu.c:410`).
- **An oversized payload** is a request whose payload is over 64 MB. icudad refuses it and drops the client, and
  forwards none of it.
- **Small messages** are whole almost at once, so posted writes stay pipelined. Whole messages are coalesced into
  sends of at most 2 KB.
- **Bulk writes** become store-and-forward. Compared with the earlier build, which streamed the payload as it came,
  the 3× runs show +7.0 µs against +5.7 µs for a 4 KB write and +69.9 µs against +63.1 µs for 1 MB. Both
  differences are about the size of the run-to-run spread; an earlier 1× run of the streaming build showed +9.0 µs
  and +70.3 µs.
- **Half-close:** a client that ends its sending side (end of file) is still sent the replies it is owed, as
  server.c would send them. To a client that has died the send fails, and the rest is dropped.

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

`build/tgbench build 3` (3× the default iteration counts), store-and-forward build. The `make bench` run at 1×
gave the same added p50 within 0.4 µs for the small ops, within 1.6 µs for the 1 MB write and within 0.9 µs for
MAP_SYSMEM_FD.

| op | n | direct p50 / p99 / max (µs) | via icudad p50 / p99 / max (µs) | added p50 | added p99 |
|---|---:|---:|---:|---:|---:|
| CFG_READ (sync) | 60000 | 4.5 / 12.3 / 54.2 | 9.2 / 24.0 / 325.7 | +4.7 µs (+105%) | +11.7 µs (+95%) |
| MMIO_READ 4 B (sync) | 60000 | 6.0 / 13.1 / 53.5 | 11.5 / 25.0 / 64.2 | +5.6 µs (+94%) | +11.8 µs (+90%) |
| 16 posted MMIO_WRITE 4 B + 1 read | 15000 | 24.8 / 43.2 / 71.2 | 32.0 / 49.5 / 90.8 | +7.2 µs (+29%) | +6.3 µs (+15%) |
| MMIO_WRITE 4 KB + read fence | 15000 | 8.8 / 15.8 / 62.3 | 15.7 / 28.4 / 62.6 | +7.0 µs (+80%) | +12.7 µs (+80%) |
| MMIO_READ 4 KB | 15000 | 6.2 / 15.7 / 38.8 | 12.1 / 30.5 / 66.5 | +5.9 µs (+94%) | +14.8 µs (+94%) |
| MMIO_WRITE 1 MB + read fence | 900 | 71.1 / 153.6 / 208.5 | 141.0 / 269.2 / 317.3 | +69.9 µs (+98%) | +115.6 µs (+75%) |
| MMIO_READ 1 MB | 900 | 53.9 / 142.0 / 226.2 | 108.4 / 256.2 / 366.0 | +54.5 µs (+101%) | +114.2 µs (+80%) |
| MAP_SYSMEM_FD 64 KB | 100 | 8.8 / 27.0 / 48.2 | 21.9 / 73.5 / 83.9 | +13.1 µs (+149%) | +46.4 µs (+172%) |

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
write about 0.45 µs (7.2 µs per 16-write burst) gives an estimate of **roughly 60–150 µs per token, about 0.4–0.9%**.
That is an upper-bound style estimate. It assumes every async read is waited on and that the hop overlaps nothing.

## Caveats

- **These numbers measure the proxy hop only.** The mock answers from memory in a few µs, while the real server
  goes through IOKit and the card. The relative figures (+100%) therefore overstate the cost against real round
  trips, which are much slower. A polling read that waits on the card pays the hop once per poll, not once per
  wait. The go / no-go decision needs the next step: the read-only measurement against the real server.
- The mock follows tinygrad's `serve.py` for PROBE, MAP_SYSMEM, SYSMEM_READ/WRITE and PING. The real `server.c`
  rejects these with status 1 and does **not** consume PROBE's payload. SYSMEM_READ is only a test convenience here.
  macuda never sends any of them.
- The design is two threads, one blocking reader per direction. When a client leaves, icudad waits for and drops the
  replies still owed to it, and closes any orphaned fd, before it accepts the next client.
- `make test` (`build/tgtest`, 171 checks) covers byte identity on every op, queueing, and killed clients. For a
  cut message, the mock behind icudad traces every request it reads, and the test checks that nothing of the cut
  message reached it: neither its header nor any byte of its payload in the BAR. The test also covers the oversized
  refusal (header and payload in one send, and header first), half-close, the path guard, headers split across
  reads, and upstream death. It passed 30 runs out of 30 in a row.
- **Mutations** each fail named checks. On this build: restoring partial forwarding plus zero-fill, the half-close
  delivery, and the payload limit. On the earlier streaming build: fd passing, header holding, owed-reply draining,
  reply-header reassembly and send ordering. Client
  reads time out after 5 s, and the whole run after 120 s.
