# Roadmap

| # | Phase | Card? | Done when |
|---|---|---|---|
| 0 | **icudad proxy prototype and its cost.** A pass-through proxy for the TinyGPU protocol, run against macuda's mock TinyGPU server. Measure the added round-trip per MMIO_WRITE / MMIO_READ / CFG op, then run one macuda step through it on the card. | mock first, then one card run | p50/p99 added latency per op on record; a go / no-go for the proxy design against the doorbell path's budget |
| 0.1 | **Phase 0 on mock: done 2026-11-19.** icudad forwards only whole, validated messages of server.c's 8 commands (one validator, `tg_req_check`, before any arithmetic; also refuses server.c's own unchecked BAR >= 6, offset+length wrap and MAP_SYSMEM_FD rounding wrap); unknown commands are answered status 1 locally; the real-socket guard resolves the full path and compares dev+inode. 230 checks, two fresh-context review rounds. Added p50 about +5 us per synchronous round trip, about +70 us per MB; see docs/phase0-results.md. Next: the read-only measurement against the real server (no bus mastering, no DMA), owner's go first. | mock | done |
| 1 | **Ownership.** icudad tracks bus mastering and DMA maps from the traffic it forwards; client disconnect → bus master off and quiesce; it spawns and supervises the TinyGPU server; launchd keeps it and runs a bus-master-clear one-shot if it dies. | mock, then fault test with the owner present | fault-injection suite green; on the card, SIGKILL of the client and of the server both end with PCI_COMMAND bus master off and no panic |
| 2 | **Driver import.** libtinynv → libicuda, shim, with ported files headed by their macuda commit; recovery ops (quiesce, regs) in C. | mock / null device | macuda's offline test suite passes in this tree |
| 3 | **CLI and state.** `icuda doctor/run/serve/quiesce/smi/install`; the persisted card state machine; re-enumeration count guard. | read-only, then card | from-zero install on a clean Mac walked once |
| 4 | **Multi-arch release.** One binary set for sm_86 + sm_120a, relocatable, staged and packaged. | null device, then card | a moved release runs a model on the 3060 |
| — | **Upstream.** The TinyGPU dext fix (bus master off before `CompleteDMA` in `Stop_Impl`), with tinygpu_releases#2 referenced. Draft: macuda `logs/upstream/`. | — | owner sends it |

Phase 1 notes: icudad's PCI_COMMAND tracking matches only a CFG_WRITE at offset 4; any CFG_WRITE whose range covers offset 4-5 (e.g. a 4-byte write at 0x04 or a wider one from 0x00/0x02) must count too. The guard checks before connect, which is not atomic with it.
