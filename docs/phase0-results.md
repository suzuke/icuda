# Phase 0: what the icudad hop costs (mock only)

**Result:** on the mock, icudad adds about **+5 µs at p50, and +11 to +15 µs at p99, to each synchronous round
trip**: CFG_READ, a 4-byte MMIO_READ, a 4 KB read, or a 4 KB write followed by a read. That roughly doubles a direct
round trip on this machine. Posted writes stay pipelined: a burst of 16 posted writes plus one read costs about
+7 µs in total, not 17 × 5 µs. Bulk data pays for a second copy, about +63 µs per MB read and +73 µs per MB written.

## The forwarding rules

These rules come first, in this order, and performance comes after them:

1. **Nothing reaches upstream unless it is a whole, valid, allowlisted request.**
2. **icudad never rewrites content.**
3. **When in doubt, icudad drops the client and never guesses.**

**Allowlist and framing, from server.c only** (`common/tg.h`, which cites a server.c line for every entry):

| command | request payload | reply |
|---|---|---|
| MAP_BAR | none | 17 bytes |
| MAP_SYSMEM_FD | none | 17 bytes, plus an fd on status 0 |
| CFG_READ | none | 17 bytes |
| CFG_WRITE | none | 17 bytes |
| RESET | none | 17 bytes |
| MMIO_READ | none | 17 bytes, plus arg1 bytes on status 0 |
| MMIO_WRITE | arg1 bytes | none (posted) |
| RESIZE_BAR | none | 17 bytes |

- **Any other command** (PROBE, MAP_SYSMEM, SYSMEM_READ/WRITE, PING and the rest) is answered by icudad itself.
  It sends what server.c's `default` sends: status 1, resp0 0, and no payload consumed (server.c:249-252). Nothing
  is forwarded, and the answer goes in its place in the reply stream. The bytes that follow are parsed as the next
  request, as server.c would read them. So a CFG_WRITE hidden behind a "SYSMEM_WRITE" is seen, logged, validated
  and forwarded as the CFG_WRITE it is.
- **One validation.** Every request passes `tg_req_check` once, as soon as its 33-byte header is in hand and before
  any arithmetic on its fields. No path goes around it. It refuses:
  - an MMIO length over 64 MB, which is server.c's `BULK_BUF_SIZE` (`server.c:40`); MMIO_WRITE `recvall`s into that
    buffer unchecked, and macuda's `tg_wr_block` does not chunk;
  - a BAR index of 6 or more (`validate_bar` takes a `uint8_t`, `server.c:167`, but `g_bars` is indexed with the full
    u32);
  - an offset + length that wraps (it would pass `validate_bar`);
  - a MAP_SYSMEM_FD size whose page rounding wraps (`server.c:137`).
  
  A refused request means the client is dropped, and nothing of that request is forwarded. All size comparisons
  are written so that they cannot overflow.
- **Whole messages only.** A request goes upstream only once it has arrived whole, header and entire payload. If a
  client dies mid-message, the partial message is dropped and not one byte of it reaches the server. Small
  requests are whole almost at once, so posted writes stay pipelined; whole small requests are coalesced into
  sends of at most 2 KB. Bulk writes are store-and-forward: about +1 µs at 4 KB and +7 µs at 1 MB against the
  earlier streaming build, which is about the size of the run-to-run spread.
- **The guard.** `${TMPDIR}tinygpu.sock` and the same name in the Darwin temp directory are refused as spelled,
  fully resolved (symlinks in every component, the last one included), and by device and inode (hard links).
- **Half-close.** A client that ends its sending side is still sent the replies it is owed, as server.c would send
  them.
- **The mock matches server.c.** It handles the same eight commands. Errors are status 1 with resp0 0 and no
  message, and every other command gets status 1. It logs DANGER and ends the session on anything that would hurt
  server.c: a BAR index of 6 or more, a length over 64 MB, or an offset + length that wraps.

## Method

- `make bench` runs `build/tgbench build [scale]`. It starts two instances of `build/mock_tg`, one reached directly
  and one through `build/icudad`, each on a socket in a fresh `/tmp/icuda-p0.XXXXXX` directory. Then it runs every op
  on both paths in alternation (direct, proxied, then proxied, direct, …), so drift in clock or load hits both paths
  equally. Each op gets a warm-up before timing.
- Time is client wall time (`CLOCK_UPTIME_RAW`) from the first byte sent to the last byte received. A posted write
  has no reply, so the write rows end with a 4-byte read that acts as a fence.
- The client follows macuda's `pci_tinygpu.c`: the header and the payload go in separate sends. An fd reply is one
  `recvmsg` that must return 17 bytes.
- MAP_SYSMEM_FD is checked outside the timed span. The client mmaps the fd and finds the server's (iova, length)
  table at its head. SYSMEM_READ is not used, because server.c does not handle it.
- Socket buffers: like the real client and server, every end asks for 64 MB. On the bench's direct client socket,
  `getsockopt` reads back 8 MB for both buffers (`kern.ipc.maxsockbuf` = 8388608). The other ends make the same call
  but were not read back.
- Machine: Mac15,9 (Apple M3 Max, 16 cores), macOS 15.5 (24F74). The machine's load was not measured, and no card was
  used.

## Numbers

These are from `make bench` (1× iteration counts) on the final build: server.c-only allowlist, one validation,
whole-message forwarding. **The machine was not idle.** The load average was 5.8 on 16 cores, from other users'
jobs (about 3 cores of Python) that I could not stop. An earlier 3× run of the store-and-forward build, at a similar
load, agreed within 0.6 µs at p50 on the small ops.

| op | n | direct p50 / p99 / max (µs) | via icudad p50 / p99 / max (µs) | added p50 | added p99 |
|---|---:|---:|---:|---:|---:|
| CFG_READ (sync) | 20000 | 4.3 / 11.8 / 18.7 | 8.9 / 23.3 / 52.3 | +4.6 µs (+108%) | +11.5 µs (+98%) |
| MMIO_READ 4 B (sync) | 20000 | 5.8 / 15.5 / 79.6 | 11.0 / 30.2 / 8684.8 | +5.3 µs (+92%) | +14.7 µs (+95%) |
| 16 posted MMIO_WRITE 4 B + 1 read | 5000 | 25.3 / 37.5 / 86.7 | 32.0 / 47.1 / 91.9 | +6.7 µs (+26%) | +9.5 µs (+25%) |
| MMIO_WRITE 4 KB + read fence | 5000 | 6.0 / 13.8 / 36.2 | 11.6 / 24.9 / 59.0 | +5.6 µs (+92%) | +11.1 µs (+80%) |
| MMIO_READ 4 KB | 5000 | 5.7 / 14.2 / 40.3 | 10.9 / 25.6 / 62.9 | +5.2 µs (+91%) | +11.5 µs (+81%) |
| MMIO_WRITE 1 MB + read fence | 300 | 82.0 / 159.6 / 170.2 | 155.0 / 293.8 / 309.3 | +73.0 µs (+89%) | +134.2 µs (+84%) |
| MMIO_READ 1 MB | 300 | 72.5 / 143.8 / 154.5 | 135.9 / 256.3 / 288.4 | +63.4 µs (+87%) | +112.5 µs (+78%) |
| MAP_SYSMEM_FD 64 KB | 100 | 11.2 / 18.8 / 31.0 | 25.1 / 53.0 / 69.0 | +14.0 µs (+125%) | +34.3 µs (+183%) |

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
- The design is two threads, one blocking reader per direction. When a client leaves, icudad delivers the replies
  still owed to it if it is still reading, or drops them and closes any orphaned fd if it is gone, before it accepts
  the next client.
- **Deviations from server.c, all deliberate (rule 3).** An MMIO_READ over 64 MB, or one with BAR 6 or more, would
  get status 1 from server.c (or, for the BAR, an out-of-bounds read inside server.c). icudad drops the client
  instead. An offset + length that wraps would pass server.c's check, and icudad refuses it.
- `make test` (`build/tgtest`, 230 checks) covers:
  - byte identity on every allowlisted op;
  - the unknown commands 0, 8, 9, 10, 12 and 200, answered by icudad, with the mock seeing nothing of them;
  - a CFG_WRITE smuggled behind a SYSMEM_WRITE;
  - queueing, killed clients and half-close;
  - 15 adversarial headers: the wrap values k = 0, 1, 32 and 33 (k = 33 is a valid zero-length write and is
    forwarded); lengths of 64 MB + 1, 2^63 and 2^64-1 for MMIO_WRITE and MMIO_READ; BAR 6 and 256; offset wraps;
    a MAP_SYSMEM_FD rounding wrap. For each, the mock sees nothing, the next client is served at once, and icudad
    then uses under 50 ms of CPU in 500 ms;
  - 200 random cuts of a mixed stream, sent in 1 to 65536-byte chunks: the mock's trace must equal exactly the whole
    messages before each cut;
  - the guard through a symlink, a hard link and a symlinked directory;
  - headers split across reads, and upstream death.
  
  It passed 30 runs out of 30 in a row. The verifier's ovf.py, ovf2.py and fuzz.py (200 trials, 0 bad) also pass
  against this build.
- **Mutations** each fail named checks:
  - the three verifier defects put back: the wrapping length arithmetic without the checks; directory-only path
    resolution without the inode compare; serve.py framing for SYSMEM_WRITE;
  - each length check alone: the 64 MB limit and the offset wrap;
  - partial forwarding plus zero-fill, and the half-close delivery;
  - on earlier builds: fd passing, owed-reply draining, reply-header reassembly and send ordering.
  
  Client reads time out after 5 s, and the whole run after 300 s.

## The read-only measurement against the real server (tooling; not yet run)

`bench/real-readonly.sh SERVER_SOCK ICUDAD_SOCK [R [N [K]]]` (R=3, N=3000, K=16) runs `build/robench` on the server's
socket and through `build/icudad --readonly` in alternating blocks. icudad is started before each proxied block and
stopped after it, because server.c takes one client at a time (`server.c:274`). Each block does the following:
PCI_COMMAND (exit 3 if bus master is on, with nothing else sent), MAP_BAR 0, then N CFG_READ 0/4, N MMIO_READ BAR0+0
(NV_PMC_BOOT_0) and N batches of K pipelined MMIO_READs, and finally PCI_COMMAND again (exit 4 if it changed). The
script records `uptime` and `pgrep -f "TinyGPU server"` before and after, and stops on a pid change or on any robench
failure. It prints the median, over R blocks, of each block's p50 and p99 per op.

- **Reads only, guarded twice.** icudad `--readonly` forwards only CFG_READ, MAP_BAR and MMIO_READ. Any other
  command drops the client before a byte of it goes upstream. robench's one send function refuses everything except
  its four exact requests. The device-write-free argument for those three commands is in `tg_cmd_readonly`
  (`common/tg.h`), citing server.c and the dext source. MAP_BAR is `server.c:205-207` → `map_bar`, `server.c:121-127`,
  which does one `IOConnectMapMemory64` into the server's own task. On the dext side, `TinyGPUDriver::MapBar`
  (`TinyGPUDriver.cpp:95-103`) does GetBARInfo + `_CopyDeviceMemoryWithIndex`.
- **The guard bypass.** The real socket is used only by icudad with `--readonly` AND `ICUDAD_REAL_READONLY_OK=1`, as
  its upstream (never as its listen path), and by robench with the same env var. `make test` checks the full matrix
  with a fake TMPDIR. `make test-readonly` runs the whole script against a mock at a fake `${TMPDIR}tinygpu.sock`,
  including the exit-3 and exit-4 aborts.
- **Bus master may well be on at the start.** There are two cases, and the script does not decide between them;
  the owner does:
  - The dext's `Start_Impl` itself turns on IO space, memory space and bus master (`TinyGPUDriver.cpp:57-60`). If
    nothing has cleared it since the dext started, robench stops at step 1 with exit 3, and nothing else is sent.
  - macuda's `tg_quiesce` clears it when a session closes (`cuda-shim/libtinynv/src/pci_tinygpu.c:489-497`). After
    a clean macuda run it should read off, and the measurement runs.

  There is deliberately no way to proceed with bus master on.
- **Precondition: no other client on the server.** If another client is connected, robench gets no reply and exits
  5 after 5 s. Its queued request is then answered later, to a closed socket, and server.c has no SIGPIPE handling.
- If memory decode (bit 1) is off, robench maps no BAR and skips the MMIO rows (`mmio=skipped`).

## Real server, read-only (2026-11-19 22:22)

`bench/real-readonly.sh` against the real TinyGPU server (pid 57296, unchanged), RTX 3060 (GA106, chip id 0xb76000a1,
vendor/device 0x254410de), PCI_COMMAND 0x0003 (bus master off) before and after every block. Reads only:
CFG_READ, MAP_BAR 0, MMIO_READ BAR0+0. Three alternating direct / proxied blocks, N=3000, K=16; load average 3.2-4.3
from other users' jobs. Median over the blocks of each block's p50 / p99, in microseconds:

| op | direct p50 | direct p99 | via icudad p50 | via icudad p99 | added p50 | added p99 |
|---|---:|---:|---:|---:|---:|---:|
| CFG_READ (sync) | 26.79 | 50.21 | 30.21 | 50.25 | +3.42 (+13%) | +0.04 |
| MMIO_READ 4 B (sync) | 8.42 | 13.33 | 12.83 | 20.08 | +4.41 (+52%) | +6.75 |
| 16 pipelined MMIO_READs | 85.71 | 104.88 | 98.00 | 128.54 | +12.29 (+14%) | +23.66 |

Per decoded token (macuda's counts: about 44 posted writes, 6 async reads, 1-18 sync reads): roughly +15 to +90 us,
0.1-0.6% at 62 tok/s. **Go** for the proxy as the TinyGPU-era owner. Note the server serialises: 16 pipelined reads
cost 5.4 us each against 8.4 us synchronous, so the real ceiling is the socket transport itself, which an own
DriverKit extension with BARs mapped into the driver would remove.
