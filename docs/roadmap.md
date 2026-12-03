# Roadmap

## Forward roadmap (2026-11-23, updated 2026-12-01)

This is the current plan; the dated notes below preserve the project's history. Card tests, installation and deployment remain the owner's decisions.

### Phase 0 — foundations: done

- Driver port with icudad as the owner; 0.5B and 7B model outputs matched the CPU reference. The quiet-machine 0.5B benchmark was within 1% of macuda (see [bench-results.md](bench-results.md)).
- Card fault stages 1 and 2 passed on the new recycle path. A boot-trace replay is in the offline gate; its boundary and the raw-write limitation are in [replay-scope.md](replay-scope.md).
- Ownership phase 1 was reviewed; the four must-fix findings were fixed and merged.

### Phase 1 — protection in everyday use: done (declared by the owner 2026-11-23)

Closed with what userspace can do. On the card, client death and icudad death never panicked the machine and the service recovered by itself. Accepted residue: icudad's death still costs one ignored DART event before any userspace clear (stage 3, two runs); removing it needs the dext or server fix reported upstream (tinygpu_releases#3) or D0. A stuck server, a competing session and a dead supervisor are covered on mocks only. Userspace protection layers are frozen: no new layer unless a card-observed failure needs one.


- Fast-clear and its mock rehearsal are merged ([fast-clear.md](fast-clear.md)); its three must-fix and one should-fix review findings are fixed and merged. The null-open failure and concurrent recorder publication tests from the earlier review are merged.
- The owner validated the plist opt-ins and the 100-second stop grace on the card on 2026-11-23: boot, model, client kill and service stop passed (details below). Supervisor-owned server mode and the cold helper were then validated on the card the same afternoon, and stage 3 (icudad SIGKILLed mid-decode) was run twice: no panic either time; the second run passed a reading rule written for it, but the repo rule in test/card/kill-client.sh would still fail it (details below).
- Optional supervisor-owned server mode uses a per-user cooperative lock and checks for foreign servers and socket replacement. With that job active, do not run macuda programs directly or `tools/tinygpu-server.sh`; use icudad. An uncooperative starter can still race the checks: a private mock reproduced two live servers after both checked first. The owner accepted this limitation on 2026-11-23; see [launchd/README.md](../launchd/README.md).
- An opt-in cold helper resets resident firmware after each client and verifies WPR2 down, with a second icudad clear; it is off by default. On the card (2026-11-23) it reset resident firmware in 0.41 s with bus mastering off throughout, and the owner reported the fans back to normal; since 68a62cd it also runs once at start, which brought the card cold after stage 3 killed icudad together with its client ([launchd/README.md](../launchd/README.md)).
- Exit: every CUDA program goes through icudad; client or icudad death cannot panic the machine. Mock evidence alone does not establish this exit condition: a stuck server, competing session or dead supervisor can still prevent a timely clear.

### Phase 2 — public alpha: the repository is public since 2026-11-30

- Owner decisions: ~~whether to rewrite author-email history~~ (decided 2026-11-28: the history is not rewritten), and ~~when to go public~~ (public on 2026-11-30, made public by the owner's decision). ~~Confirm distribution rights
  for compiled fixtures and dependencies before release.~~ Confirmed 2026-11-24: the repository ships no compiled
  GPU code, no CUDA headers and no firmware; all are fetched or built locally by the user (NOTICE documents this).
- ~~Write a from-zero install guide and walk it on a clean account.~~ Done: [docs/install.zh-TW.md](install.zh-TW.md) (English: [docs/install.md](install.md)),
  build path validated 2026-11-24 (setup, make, gate, pipeline cubins/headers/llama steps in a clean clone).
  2026-11-30: walked from a fresh GitHub clone on the test machine, with the dependencies already installed and real
  network fetches; the walk found four failing tests (fixed) and several guide errors (fixed); `make gate` then ended
  in `PASS (reduced: ...)` ([support.md](support.md)). Not done, by the owner's choice: a walk on a fresh macOS account
  or machine, so the system prerequisites (Xcode tools, Homebrew, Docker) were checked by reading only.
- ~~Publish a support matrix for GA106 and the tested Macs and macOS versions.~~ Done:
  [docs/support.md](support.md), 2026-11-23 (a second copy written on 2026-11-25 as support-matrix.md was folded
  back into it the same day). Tested: Mac15,9 (M3 Max) + macOS 15.5 +
  RTX 3060 (GA106) + Razer Core X V2. Everything else (other Macs, other GA10x, Ada, Blackwell) is untested.
- E/F audit fix status verified 2026-11-25: 6/6 high and 17/18 medium fixed; M18 (TinyGPU.app Team ID)
  deferred to phase 3. See [docs/audit/E-F-status.md](audit/E-F-status.md).
- A/B and D audit fix status checked 2026-11-25 against `b85ca96`, and the critical and high rows of each table then
  attacked by a fresh-context verifier ([audit/A-B-status.md](audit/A-B-status.md), [audit/D-status.md](audit/D-status.md)). The
  fixes date from the import of 2026-11-19/20; this is the tabulation and a re-check by reading, with no test written
  or run. A/B: the critical and all five highs fixed; H2's two icudad `connect()` calls were shown 2026-12-01 not to
  wait (a full AF_UNIX backlog is refused at once; `test/tgtest.c` part N); M8 open and latent (no backend maps a device BAR today). D: all nine highs fixed; D-H5,
  D-H9 and `tinynv_module_unload` (which the audit missed) were fixed 2026-11-25 with red tests first (merge
  `a259fa1`), on the fake exec only, not on the card. Open: D-M5 (ring capacity, deferred with a bound no code
  enforces) and D-M6 (several waits still hold `g_lock`; re-inventoried 2026-12-01, when the CE leg of the top-level
  waits was made to give the lock up, fake exec only; the rest needs stage ownership or a driver-level test first, see
  the M6 row). A poisoned exec's `cudaEventQuery` returning OK for an
  event whose recorded value is 0 was fixed 2026-12-01 with a red test first (`7560b56`), on the null device only.
- Provide a one-command offline gate including replay (CI later), and run a 1–2 hour soak test. **Soak test PASSED 2026-11-23** (18:00–19:30, owner present; main fdbf98e on the LaunchAgent with owned server and cold helper; rule fixed in advance in ~/icuda-card-logs/scripts/soak.sh; logs ~/icuda-card-logs/icuda-soak/20261123-180022): 846 back-to-back macuda clients through icudad, all exit 0. These were 705 runs of 0.5B q8 at a median 254.8 t/s and 141 runs of 7B q4 at 61.9 t/s. Greedy output was byte-identical within each model, and there were 0 kernel fault lines. Preflight was OK at every 10-minute sample, the dext instance did not change, and no process restarted. After every client the cold helper exited 0 (846 times; the card was already cold each time) and every clear read back off. After warm-up icudad's RSS went from 25.6 MB to 30.8 MB, with fds flat at 15; the server stayed at 15 MB. Not covered: client crashes under load, and the stuck-server, competing-session and dead-supervisor cases.

- Gate re-run 2026-11-25 on `b85ca96`, in a separate worktree with the LaunchAgent service running: PASS, reduced.
  All six steps passed (test-card-mock 233 checks; analyze at the 8 known findings). Not run: the boot-trace replay
  (`ICUDA_TRACE` unset; the trace is kept outside the repository), the cubin corpus and the reference image; the
  driver suite skipped 11 cases for missing inputs (test_dev, test_image, test_reloc, test_global, test_thread_limit
  and cases of test_elf_abi, test_cubin and test_cubin_malformed); 5 CUDA 12.8 fixtures were missing. The gate
  command in CLAUDE.md does not include the replay.

Added 2026-11-25, from reading the repository against this phase's exit: a stranger with a 3060, a clean Mac and no
macuda checkout runs a model.

- **Fetch paths.** Run for real on 2026-11-30 from a fresh clone: firmware (all chips), model, llama.cpp and
  stable-diffusion.cpp, each matching its pins. Still no recorded pull of the pinned CUDA image (it was already
  present).
- **The install guide's link step.** As written until 2026-11-25 the guide built with the default `SHIM_ARCH`
  (sm_120) and handed that build to the sm_86 pipeline; `toolchain/link-llama.sh` does not check the shim's
  architecture, and [first-model.zh-TW.md](first-model.zh-TW.md) says a 3060 cannot run that. The guide now follows
  the recipe that ran on the card (`SHIM_ARCH=sm_86` into `build/sm86`). This was corrected by reading, not by
  running; the 2026-11-30 walk built and linked with it (`llama-simple`, `llama-bench`, `llama-server`,
  `test-backend-ops`, `sd-cli` for sm_86) but did not run them on the card.
- **The release list in [import-plan.md](import-plan.md)** ("Must be settled before any public release") was not
  closed when the repository went public on 2026-11-30, and is still open: whether application GPU code can reach host memory (item 1), the M18 remainder of item 2, and
  `tensor_unlock.c` reviewed by a human or rewritten (item 3; an audit was written on 2026-11-25,
  [audit/tensor-unlock-audit.md](audit/tensor-unlock-audit.md), and whether it settles the item is the owner's
  call; on 2026-12-01 the owner chose to run on the audit and the run book without a human review, so the review
  itself is still open). Item 5 is not struck through either.
- **Stage 3's rule.** `test/card/kill-client.sh` fails on any DART fault from the second of the kill onwards, so it
  fails both 2026-11-23 runs, whose one ignored event is accepted residue (phase 1 above). The rule that passed the
  second run is outside the repository (`~/icuda-card-logs/scripts/stage3b.sh`), and so are the soak's script and
  rule. Settled 2026-11-25: both rules are recorded, nothing added or dropped, in [card-run-rules.md](card-run-rules.md); the
  scripts stay outside, because they name this machine's paths and macuda's binaries; the repository rule is left as
  strict as it is, and stage 3 is expected to fail it until the dext fix. Its failure message now says "from the
  second of the kill onwards", which is where the count starts (it said "after the clear" until 2026-11-25).
- **Evidence outside the repository.** The card logs this file cites are under `~/icuda-card-logs`. A reader of a
  public repository cannot see them or rerun the soak.
- **Documents brought up to date on 2026-11-25:** README (it named stable-diffusion.cpp as running and listed an
  `icuda` CLI that is not written), ownership-status.md, fast-clear.md, launchd/README.md, the "Not run" section of
  build.md, the tensor unlock notes in port-status.md, and the troubleshooting table of the install guide.
  2026-11-29: a thin `icuda` CLI now exists (doctor, run, serve, sd, bench, version; see row 3 of the table below).
- **Branches.** Cleaned up 2026-11-25 with the owner's go: `origin/feat/ownership` and `origin/feat/boot-trace`
  deleted (every commit not matched by `git cherry` has a same-titled commit in main) and the local
  `fix/kill-client-private-var` deleted (superseded by `b85ca96`). `examples/llama-bench` stays, unmerged.
- **Not planned: icudad scrubbing VRAM at session end.** Owner decision, 2026-11-27: the threat model covers clients
  that go through libicuda, and libicuda zeroes the memory it hands out (`cudaMalloc` and kernel local memory,
  fix/alloc-zero, 2026-11-26). A client that bypasses libicuda can still read what the previous session left in VRAM;
  that is out of scope. The fail-closed cold-helper handover (fix/cold-gate, abf45b1) was reverted for the same reason.
  Measured for the record (~/icuda-card-logs/icuda-pramin/20261127-212711, probe on the unmerged feat/pramin-probe):
  on the cold card the BAR0 PRAMIN window reaches all of VRAM, BAR1 is 256 MiB, writes run at about 71 MB/s and
  reads at about 1 MB/s.
- **Inputs to the two owner decisions above** (both now made). The history question is settled (2026-11-28: not rewritten). What weighed against it: rewriting the author-email history changes every hash: the Makefile
  pins four commits of this repository for its red tests (`OWN_PREV`, `P0`, `RED1`, `RED2`), and this file cites
  about a dozen more. For the date: the fetch paths and the clean-machine walk are the two items a stranger cannot
  work around; the rest can ship as stated limits.

### Phase 3 — broaden

- Support more programs, including llama.cpp server, whisper.cpp and cuBLAS users, by filling CUDA API gaps; add 8B–14B q4 models.
- Consider performance work only where [fence-analysis.md](fence-analysis.md) justifies it; measured proxy overhead is currently under 1% in the documented quiet-machine comparison.
- Support multiple concurrent clients; expand to more GA10x and Ada cards when hardware is available.
- Status 2026-11-25. Card run of 2026-11-25 (iCuda `4133cc9`, rules written first; ~/icuda-card-logs/icuda-dverify/20261125-212502): llama-simple
  unchanged after the D fixes (plain, `TINYNV_SYNC=1`, `TINYNV_DOWNLOAD_VIA_COMPUTE=1`: identical text, 0 kernel
  fault lines; the D failure paths stay verified on the fake exec only); test-backend-ops 20588/20588 on CUDA0, 7072
  cases skipped as not supported by ggml-cuda and not compared with native CUDA; llama-server `-np 4` 12/12
  requests; its default log shows neither the device nor the offload line, and a rerun with `-v` shows both
  (`using device CUDA0 (GA106 (sm_86))`, `offloaded 25/25 layers to GPU`). The `icuda` CLI (row 3 of the table below) was not written then (2026-11-29: a thin wrapper exists, with doctor, run, serve, sd, bench and version; quiesce, smi and install are still not written); `tools/preflight.sh` already detects a
  re-enumerated card, and the persisted state machine of design.zh-TW.md is not there. The re-enumeration count guard is: preflight counts the live dext processes (leaked instances only die on reboot, so the live count is the per-boot count), warns at 2 to 4 and ABORTs at 5 or more with a reboot-the-Mac reason (hardcoded thresholds; source: tinygrad/tinygpu_releases#2, kernel panic after 8 leaked instances).
  stable-diffusion.cpp: ported 2026-11-29 (`toolchain/fetch-sd.sh`, `toolchain/sd.sh`, [examples/sd](../examples/sd/README.md));
  one card run each with CUDA graphs on and off, SD 1.5 512x512 4 steps, byte-identical PNGs, PSNR 44.51 dB against the
  CPU (support.md). Tensor unlock was measured on this card with macuda on
  2026-11-18 (FP16 GEMM 1.45x at 4096³, 1.44x at 8192³, 1.10x at 2048³); its port here (`TENSOR_UNLOCK=1`) ran on the card on
  2026-12-01 and reproduced it: 1.090x / 1.459x / 1.450x at 2048³ / 4096³ / 8192³, 14 steps valid, no fault lines
  ([audit/tensor-unlock-audit.md](audit/tensor-unlock-audit.md)). The stock `SS0` difference is closed as not a discrepancy of this run: macuda's own
  2026-11-18 logs show both `0x51000104` and `0x71000104` before firing, on a card that opened cold, so bit 29 varies in
  the stock state; why it varies is unknown. icudad's joblog ends every RESET it takes up with exactly one line, WHO being
  `client N: client-issued RESET` or, in the cold helper's session, `cold helper: RESET`: `icudad: WHO -> ok (status 0)
  after X ms` or `-> error (status S) after X ms` (written to the requester), `-> ok (status 0), not delivered (REASON)
  after X ms` or `-> error (status S), not delivered (REASON) after X ms` (reply taken, writing it to the requester
  failed), `icudad: WHO not delivered (REASON) after X ms` (sent to the server, the session ended before its reply
  reached the requester) or `icudad: WHO never sent to the server (REASON) after X ms`. REASON is `client gone`,
  `icudad stopping`, `server failed` or `icudad internal error`. A RESET refused before forwarding (readonly mode, a
  failed request check, a refused client, a message cut short) gets no RESET line. The full meanings, and the three
  untested paths, are in the audit's open items. Test debt from the 2026-12-02 review, closed: `reset_joblog_cold` is measured by `make test-red-own` against an icudad built from cd38c00 (`OWN_COLD_PREV`), which has `--cold-helper` but not 06ee039, and goes red at the attribution checks (owntest.c:715-716; `owntest --old` accepts a red at startup too, so the target alone does not pin where it goes red); `test-red-own` also builds `cold-fake`, whose absence made the case fail at startup under any baseline. test-tsan runs all eleven `reset_joblog*` cases (owntest, 214 checks, no ThreadSanitizer report). Open: the human review above.
  `shim/docs/api-coverage.md` lists 88 entry points (44 complete, 36 partial, 8 stub) but not which program needs
  which, so each new program starts with an offline link and coverage run.
  Coverage read 2026-11-25 for `llama-server` and `test-backend-ops` (by reading source and symbols; nothing run):
  both link, with no API missing; of the 84 they use, 42 are complete, 35 partial, 7 stub. No API has to be added
  before their first card run. What the card run should look at: `test-backend-ops` first (it reaches the partial
  cuBLAS paths used on sm_86: Strsm, batched Sgemm, GemmEx); then `llama-server --parallel 4`, whose changing batch shapes update CUDA graphs more often than
  the fixed shapes run so far; and its prompt cache, which may call the `cudaHostRegister` stub (ggml then falls back
  to plain copies; `--cache-ram 0` turns that path off for a comparison). `GGML_CUDA_GRAPH_OPT=1` is unsupported
  ([support.md](support.md)).
- Prompt cache in Mac RAM, measured 2026-11-26 (card logs `~/icuda-card-logs/icuda-cacheram/20261126-001637`, Qwen2.5-7B
  Q4_K_M, one slot, prompts of random dictionary words, 3 runs per length, one generated token per request):
  llama-server's `--cache-ram` hit 9/9 times on the card, each hit giving the same token as the full prefill. The
  server's log times the restore at about 2.4–2.7 GB/s (896 MiB at 16384 tokens in 350 ms; the link speed during the
  copies was not read), and a hit took 0.07–0.13 of a full prefill's wall time.
  Prefill compared with the Mac's Metal (llama-bench, same pinned llama.cpp, `-fa 1`, synthetic tokens, 3 runs on a
  shared machine at load 4–7; the 16384 runs spread 305–382 t/s): 2.66 / 13.98 / 49.6 s at 2048 / 8192 / 16384 tokens,
  against 0.92 / 4.17 / 9.72 s on the card (server prompt time, `flash_attn = auto`, flash-attention kernels loaded).
  Decode on 7B: Mac 14.9 ms per token (tg128, `~/icuda-card-logs/xdev-spec-estimate-20261125`); the card figure is 61.9 t/s (16.2 ms) from a macuda
  record whose conditions are not recorded, so the Mac is about 10% faster, not measured side by side.
  Inference, not measured: for a model that fits in 12 GB, the card alone is faster at prefill and close at decode, so
  the simple setup is the whole model on the card with `--cache-ram` as a large KV store in Mac RAM; splitting prefill
  (card) from decode (Mac) is recommended against for now (2026-11-26, not an owner decision). Not measured: other
  models, `-ctk/-ctv` quantised caches, `--slot-save-path` to disk, and loading a CUDA-saved state into Metal.
- llm.c FP32 (karpathy/llm.c `f1e2ace6`, the first non-ggml CUDA program), 2026-11-26: `test_gpt2_fp32.cu` and
  `train_gpt2_fp32.cu` build unmodified (`toolchain/build-llmc.sh`) and link with no API missing. On the card
  (iCuda `6ae82fd`, ~/icuda-card-logs/icuda-llmc/20261126-171847) the test ran cleanly (rc 0, preflight, pids and
  kernel lines clean) but every logit, loss and gradient was NaN: FAIL. Inferred cause, not shown on the card: its
  attention reads the never-written upper triangle of `att`, so it relies on `cudaMalloc` returning zeroed memory
  (upstream memsets for this reason in `train_gpt2.cu`), and iCuda's `cudaMalloc` does not zero (code reading; stale
  contents inferred). The trainer was not run on the card. Open: whether `cudaMalloc` should zero, as NVIDIA's driver does in
  practice.
  Resolved the same day (fix/alloc-zero, merged here as `84bb384`; ~/icuda-card-logs/icuda-llmc/20261126-180315):
  `cudaMalloc` memory is now zeroed on the card before it is handed out. The leak itself was shown first: a client
  filled 256 MiB with 0x5c and exited, and a second client on the old driver read all of it back as 0x5c (on the new
  one, 0 non-zero bytes). With the same device code (both fatbins byte-identical to the NaN run's), the test PASSES:
  logits, loss, every gradient and all ten steps match, no NaN. The trainer ran its default epoch (B=4 T=1024, 74
  steps): train loss 4.287 to 3.383, val 4.514 to 3.492, median 1105.7 ms per step, with a coherent sample. At the CPU
  baseline's B=4 T=64: median 101.6 ms per step over steps 1-40, against 1929 ms on the Mac CPU (measured under
  load); step 1's loss matches the CPU run to 3e-5; later steps differ (up to 0.30), as expected: the CUDA trainer's
  default learning rate is 3e-4 and `train_gpt2.c` uses 1e-4.

- **Not planned for now: PyTorch.** Owner decision, 2026-11-28: it needs cuDNN and the dynamically linked CUDA
  libraries, far from the statically linked shim of today. The README says so.

### Phase 4 — beyond TinyGPU's limits

- The upstream report about the dext not clearing bus master at Stop was filed on 2026-11-23 with the owner's go: tinygrad/tinygpu_releases#3 (the dext fix in `Stop_Impl`, and a server-side clear in `cleanup()` that covers a killed client).
- Evaluate an independent dext or an icudad-only server; Apple signing and SIP are the owner's decisions.
- Status 2026-11-25. tinygpu_releases#3 is open with no reply. The D0 prototype (`dext/`,
  [d0-spec.zh-TW.md](d0-spec.zh-TW.md)) has been compiled unsigned and never loaded; its next steps (an Apple developer account
  with the "DriverKit PCI (development)" entitlement, or SIP off) are the owner's, in [d0-runbook.zh-TW.md](d0-runbook.zh-TW.md).

## Historical roadmap and notes

Order follows the owner's priority (2026-11-19): a model running on iCuda first, never below macuda's safety level; the full ownership work (phase 1) follows. Phase 2 imports module by module per docs/import-plan.md (review, then keep / fix / rewrite).

| # | Phase | Card? | Done when |
|---|---|---|---|
| 0 | **icudad proxy prototype and its cost.** A pass-through proxy for the TinyGPU protocol, run against macuda's mock TinyGPU server. Measure the added round-trip per MMIO_WRITE / MMIO_READ / CFG op, then run one macuda step through it on the card. | mock first, then one card run | **done 2026-11-19**: read-only run on the real server, +4.4 us p50 per sync MMIO read, about 0.1-0.6% per token; go (docs/phase0-results.md) |
| 0.1 | **Phase 0 on mock: done 2026-11-19.** icudad forwards only whole, validated messages of server.c's 8 commands (one validator, `tg_req_check`, before any arithmetic; also refuses server.c's own unchecked BAR >= 6, offset+length wrap and MAP_SYSMEM_FD rounding wrap); unknown commands are answered status 1 locally; the real-socket guard resolves the full path and compares dev+inode. 230 checks, two fresh-context review rounds. Added p50 about +5 us per synchronous round trip, about +70 us per MB; see docs/phase0-results.md. Next: the read-only measurement against the real server (no bus mastering, no DMA), owner's go first. | mock | done |
| 1a | **Status 2026-11-20:** step (1) `common/tg` merged 2026-11-20 after two verifier rounds (302 + 329 checks, ASan/UBSan, analyze clean). **Transport and owner-side clear, then the card gate** (decisions in design.zh-TW.md, audit A/B). (1) `common/tg` shared layer: reply check, deadline-bounded stream engine, MMIO_WRITE chunked under 64 MB, red tests for the audit findings first. (2) In parallel: icudad's unconditional bus-master clear on client disconnect (drain owed replies first, read back), and libicuda's TinyGPU backend behind a status-returning interface. (3) **Gate before the first model on iCuda:** card fault test with the owner present, SIGKILL of the client mid-run → bus master off, no panic. | mock, then card with the owner | **passed 2026-11-20** (see the note below) |
| 2 | **Driver import (done 2026-11-20; first model PASS on the card).** libtinynv → libicuda, shim, with ported files headed by their macuda commit; recovery ops (quiesce, regs) in C. | mock / null device | macuda's offline test suite passes in this tree |
| 1 | **Ownership.** icudad tracks bus mastering and DMA maps from the traffic it forwards; client disconnect → bus master off and quiesce; it spawns and supervises the TinyGPU server; launchd keeps it and runs a bus-master-clear one-shot if it dies. | mock, then fault test with the owner present | fault-injection suite green; on the card, SIGKILL of the client and of the server both end with PCI_COMMAND bus master off and no panic |
| 3 | **CLI and state.** `icuda doctor/run/serve/quiesce/smi/install`: since 2026-11-29 `./icuda` exists as a thin wrapper with `doctor` (tools/preflight.sh), `run` (socket, firmware and preflight checks, then the program at nice 19), `serve`, `sd`, `bench` (pass-throughs to the example scripts) and `version`; tested with stubs (test/icuda-cli-test.sh); `doctor`, `run` and `sd` ran once on the card on 2026-11-29 (`~/icuda-card-logs/icuda-cli/20261129-210158`), `serve` and `bench` not through `icuda`; `quiesce`, `smi` and `install` are not written; the persisted card state machine (not written); re-enumeration count guard (exists in `tools/preflight.sh`: live dext process count, warn at 2-4, ABORT at 5+, source tinygpu_releases#2). | read-only, then card | from-zero install on a clean Mac walked once |
| 4 | **Multi-arch release.** One binary set for sm_86 + sm_120a, relocatable, staged and packaged. | null device, then card | a moved release runs a model on the 3060 |
| D0 | **Own DriverKit extension, prototype** (after the first model runs). A minimal dext: map BAR0 into the driver process, clear bus mastering in the user client's Stop before completing DMA, read the chip id. Compare a register read with phase 0's 8.4 us through TinyGPU. Local only. Two ways, checked 2026-11-25: Apple DTS says there is a development-only "DriverKit PCI (development)" entitlement and calls it the more elegant flow than SIP off (developer.apple.com/forums/thread/795835, 2025-10); whether it loads with SIP on, and which account it needs, is unverified. Without a matching profile: SIP off and possibly AMFI (same thread; Apple's debugging-and-testing-system-extensions page names SIP off only). Which way is the owner's decision; if the numbers justify it, request the DriverKit PCI entitlement for public release. The transport interface is shaped for this backend from the start (import plan, module A). | card; development entitlement or SIP off | measured gain; go / no-go for the entitlement request |
| — | **Upstream.** The TinyGPU dext fix (bus master off before `CompleteDMA` in `Stop_Impl`), with tinygpu_releases#2 referenced. Draft: macuda `logs/upstream/`. | — | owner sends it; **deferred by the owner 2026-11-20** (draft kept, not sent) |

Phase 1 notes: icudad's PCI_COMMAND tracking matches only a CFG_WRITE at offset 4; any CFG_WRITE whose range covers offset 4-5 (e.g. a 4-byte write at 0x04 or a wider one from 0x00/0x02) must count too. The guard checks before connect, which is not atomic with it.

Phase 1a step 2 notes (from the common/tg verifier): a LATE latch can coexist with a partly sent chunk (tg_conn.h:50 says otherwise; tg_conn.c:274-276), so owners must check progress, not the state label, before draining; icudad records `first` only on answered entries, so a refusal after a first posted write is mislogged as out of contract (icudad.c:135-139). icudad passes a stray fd on a no-fd reply to the next MAP_SYSMEM_FD reply (confirmed, pre-existing): fix in step 2.

Phase 1a step 2(a), icudad's owner-side clear (branch feat/icudad-clear, 2026-11-20): done on mocks. icudad now forwards on one thread over common/tg_conn (deadlines from ICUDAD_*_MS); on any client end it drains (progress, not the label), clears PCI_COMMAND bit 2 unconditionally through tg_rescue_call and reads it back before accepting the next client; a timeout, an undrainable stream or a failed verify is WEDGED (upstream never closed, clients refused with server.c's refusal shape, retries with backoff). A stray fd on a no-fd reply is a protocol violation (the client dropped, the clear run); the `first` note is gone with the serial route (the engine tracks the session's first reply). A session that forwarded MAP_SYSMEM_FD is recycled after a verified clear (server.c:130,152-154,175-182; TinyGPUDriverUserClient.cpp:78-97,138-164). Policy, state machine and operator steps: the header of icudad/icudad.c. Tests: test/owntest.c (`make test`, and `make test-red` against phase 0 at 2d86c5b). Left for the card fault test (step 3): Stop_Impl with bus mastering off is reasoned from source, not observed; the 0xffff guard; --readonly's teardown has no clear (no DMA mapped); the reconnect window after a recycle; the server-side overlap of a split read with later writes is lost (serial forwarding); a zero-length MMIO_WRITE is not sent upstream; a reply the client cannot take ends forwarding for it.

Phase 1a step 2(a), verifier follow-up (same branch, 2026-11-20): every catchable terminating signal (SIGHUP, SIGQUIT, SIGALRM, SIGUSR1/2, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGEMT besides SIGTERM/SIGINT, and SIGTRAP/SIGSYS when another process sends them: si_pid tells a kill from a trap) now takes the clear-then-exit path; the crash signals keep their default action and are left to launchd plus the one-shot clear (no socket I/O from a handler: audit C1). A stop while WEDGED retries at once, then every 250 ms with capped drain/clear deadlines; the phase 1 plist should set ExitTimeOut >= 90 s (worst case with default deadlines: 30 + 30 + 3 x 5 = 75 s). --readonly tears down by the drain alone even when latched, and exits on a stop even when WEDGED. Forwarding is pipelined again (two threads, batched sends, burst receives; engine additions tg_send_batch, tg_take_reply, tg_take_ready in common/tg_conn), so the serial-route limits above (split-read overlap, zero-length MMIO_WRITE) are gone; benchmarks in docs/phase1a-results.md. Still open: the recycle race. After a recycle icudad closes and reconnects, and another process can get the server first (server.c serves one client at a time and queues the rest); icudad now logs the new session as "queued, unconfirmed", "confirmed" at its first reply, and tells a client timed out on it that the server is probably serving another process, but does not prevent it. Closing that window needs a way to end a session's DMA without ending the session (an unmap in the protocol or the dext), or holding a second, queued session before closing the first (which a one-at-a-time server would serve only after the first closes, so it still cannot exclude a third party already queued).

Phase 1a step 2 merged 2026-11-20 (fresh verifier: all items confirmed). Open low notes: a signal during a WEDGED attempt does not shorten that attempt (icudad.c:875/880/960; worst case ~45 s before the 250 ms retries); a possible lost wake-up between the reply thread's wait_client and the main thread draining g_wake (icudad.c:297/792, not reproduced); test-xport-red's `replay threads` red case is load-sensitive. Performance vs phase 0: +1 to +3 us per small sync call, about 0.04-0.36% per token at 62 tok/s (docs/phase1a-results.md); a single-threaded event loop could recover it, deferred.

Phase 1a step 3, the card fault test's tooling (branch feat/card-fault-test, 2026-11-20): ready on mocks, not yet run on the card. icudad --card takes the real server's socket as upstream only with ICUDAD_REAL_CARD_OK=1 (a separate opt-in from --readonly's; tgtest part K). test/card/kill-client.sh runs the test (preflight, icudad --card, a robench probe through it, macuda's llama-simple-null through it with macuda's emergency clear, watchdog and helper off for that command only, SIGKILL mid-decode, icudad's teardown timed, SIGTERM, a direct robench read, preflight and the kernel's DART lines, the TinyGPU pid); it never kills or closes anything on an unexpected state and prints icudad's operator steps instead. `make test-card-mock` rehearses it end to end against mock_tg at a fake ${TMPDIR}tinygpu.sock with test/card/fakeclient.c, including a card that will not stop mastering (mock fault bmstuck: icudad left WEDGED, FAIL). Runbook for the owner: docs/card-fault-test.zh-TW.md. Never run before the card run: a full macuda boot and decode forwarded through icudad on hardware (phase 0 on the card was read-only).

Phase 1a step 3, after the verifier's NO-GO (same branch, 2026-11-20): two stages. Stage 1 (`--no-kill`) is that first full macuda boot and decode through icudad, macuda's own nets on, the client ending by itself; it logs whether stage 2's socket pairing would hold. Stage 2 is the kill. The script now launches itself detached (double fork, setsid, output to run.log, a DONE marker at every end); before the kill it checks with `lsof -a -U -p` that the client's only socket is paired with icudad's listen socket, that nothing of the client's touches the server's socket, and that the server holds its listen socket plus one connection, paired with icudad's upstream; stage 2 PASS needs the kill sent, client exit 137 and bus master on at the kill (else INCONCLUSIVE, rerun). If icudad dies the operator steps give the one-shot tinynv-bmclear at once. Both client commands carry TINYGPU_APP=/nonexistent: libtinynv's watchdog takes icudad for the server, and with icudad gone its clear (no --no-start) would start TinyGPU.app on icudad's socket. Not rehearsable on mocks: the real llama-simple-null's socket count (stage 1's pairing line tells), the real watchdog's path with icudad gone, a client queued on the real server (invisible to lsof).

Phase 1a step 3, **card fault test PASSED on the card, 2026-11-20, owner present** (tooling at 2fc2d7d, logs in the icuda-card worktree under logs/card-fault-20261120-113401-nokill and logs/card-fault-20261120-114201). Stage 1 (`--no-kill`): macuda's full boot and a 128-token decode through icudad (236.6 t/s, 133,250 requests forwarded, 0 dropped or refused); icudad's clear verified after the client's end and on SIGTERM; DART fault lines 0; TinyGPU server pid 57296 unchanged. Stage 2 (SIGKILL mid-decode, macuda's emergency clear, watchdog and helper off for the client): client exit 137 at +9251 ms, icudad read PCI_COMMAND 0x0007 (bus master on), wrote 0x0003 and read back 0x0003, teardown 0.3 ms; an independent robench read gave 0x0003; preflight afterwards OK; DART fault lines 0; no panic; server pid unchanged. The gate before the first model on iCuda is met. Still not exercised on the card: icudad itself dying with bus mastering on (phase 1: launchd and the one-shot clear), the WEDGED path, and the recycle race.

First model on iCuda, **prepared offline on feat/first-model, not yet run on the card**: llama.cpp (macuda's tree at 401563f10) linked against libicuda, libicudart.a and libicublas.a for sm_86 (`build/first-model/bin/{llama-simple,llama-bench,test-backend-ops}`, nothing of macuda linked); the run is `test/card/kill-client.sh --owner-present --run-model` (runbook: docs/first-model.zh-TW.md), rehearsed in `make test-card-mock` case 21 and with the real binary through icudad on mock_tg. The offline run found that no boot could ever pass the crash-handler gate (fixed, `test_shim_api boot_gate`); the gate now refuses the boot, before bus mastering, unless every required signal carries the handler (`test_crash_gate`). The run's verdict needs every token asked for, this tree's build id, the probed 3060's device line and sm_86-only code, with the client's environment scrubbed.

**First model on the card, 2026-11-20, owner present** (logs in the icuda-first worktree, logs/card-fault-20261120-145552-model and -150014-model). iCuda's own llama-simple (build `icuda 5ad86ce07a36`, sm_86 only, no macuda library) through icudad, Qwen2.5-0.5B q8_0.
- Run 1: GSP-RM booted (cold boot, FWSEC, register sequence, 13 engines), then audit M9's enforcement refused GPU_PROMOTE_CTX's status 0x57, which macuda's working boots log 227 times; fixed in 5ad86ce (exactly that pair let through).
- Run 2: boot, model upload, 25/25 layers offloaded to "GA106 (sm_86)", and the card decoded "The capital of France is Paris. It is the largest city in Europe and the second largest", identical to the CPU reference, before GSP-RM refused an RM_ALLOC rpc (103) with result 0x56 mid-decode (around the first flash_attn module placement); the exec poisoned and llama.cpp aborted (134). Verdict FAIL (not all 32 tokens). Open: which allocation that is and why macuda's runs do not hit it (suspects: module D's local-memory grow ordering, D-H7, or another alloc made fatal by the port).
- Both runs: the client aborted with bus mastering on (PCI_COMMAND 0x0007); icudad cleared to 0x0003 and read it back, an independent read agreed, DART fault lines 0, no panic, TinyGPU server pid unchanged.
- **Run 3: PASS** (logs/card-fault-20261120-153912-model in the icuda-rmalloc worktree; build `icuda c06fba84c8c0`). The "RM_ALLOC refusal" of run 2 was a false poison: D-H5 counted a batch open before it held command space, so the arena's own wrap of the 512 KB command region (a flush, or a wait for a piece's last lap) saw it as abandoned; the quoted "rpc 103 result 0x56" was the boot's tolerated RM_USER_SHARED_DATA refusal. Fixed in c06fba8 (test_exec_poison wrap/lap/nospace, 13 of 84 red before). 32 tokens decoded on the GA106 through icudad, text identical to the CPU reference; 171 t/s end to end, eval 3.60 ms per token (277 t/s), prompt 70 t/s; client exit 0; icudad's clear verified, independent read 0x0003, DART fault lines 0, server pid unchanged. **The first model runs on iCuda.**

**llama-bench vs macuda, 2026-11-20** (docs/bench-results.md): round 1, quiet machine, tg128: macuda direct 298.7 ± 0.8 t/s, iCuda through icudad 198.2 ± 32.6, macuda's binary through icudad 170.5 ± 35.1; pp256 16291 / 10991 / 9473. The driver is on par; the gap first read as icudad's cost is, on analysis, most likely load (see the correction in docs/bench-results.md); **settled 2026-11-21 on a quiet machine: iCuda through icudad tg128 301.2 t/s vs macuda direct 302.9 (-0.6%), pp256 -1.0%** (docs/bench-results.md). Round 2 is void (load 3 → 36). Performance work moves up: count sync round trips per token, then the event loop and host-memory fence reads.

**A 7B model on the card, 2026-11-21, owner present** (icuda-rmalloc worktree, logs/card-fault-20261121-130703-model; build `icuda c06fba84c8c0`): Qwen2.5-7B-Instruct Q4_K_M (4.7 GB; in place of Llama 8B, which is not on this machine) through icudad, `--run-model` with KC_MODEL. PASS: 29/29 layers offloaded, 4168 MiB of weights in VRAM, model load 1.99 s, 32 tokens decoded, text identical to the CPU reference; eval 15.21 ms per token (65.7 t/s); client exit 0; icudad's clear verified, independent read 0x0003, DART fault lines 0, server pid unchanged. The later quiet-machine comparison was 65.75 t/s for iCuda via icudad versus 66.05 t/s for macuda direct (tg128; [bench-results.md](bench-results.md)).

**LaunchAgent on-card validation, 2026-11-23, owner present:** build `1bfa12b`, installed with both opt-ins and the 100 s grace, passed boot, a 128-token macuda model run (217.91 t/s, exit 0), client SIGKILL mid-decode, and bootout. Clear-first read 0x0003 back unchanged and session 1 was confirmed in 1.5 ms; the model's verified clear was followed by a confirmed session 2. After the kill PCI_COMMAND went from 0x0007 to 0x0003 and read back 0x0003, followed by confirmed session 3 and an independent read of 0x0003. Bootout passed SIGTERM to icudad, which cleared and exited 0; the supervisor did not need a one-shot clear, and a direct read was 0x0003. Preflight was OK before and after, kernel DART faults were zero, dext pid 760 and TinyGPU pid 57296 stayed unchanged. The owner disabled automatic loading afterwards.

**Owned server, cold helper and stage 3 on the card, 2026-11-23 afternoon, owner present** (logs ~/icuda-card-logs/icuda-launchd/, each run with a SUMMARY.md).
- *Owned server + cold helper* (build f2920f4, -152818-ownserver): the supervisor started TinyGPU as a LaunchAgent child and dext access worked. A 32-token model ran at 159.6 t/s, exit 0. A client SIGKILL mid-decode was cleared 0x0007 → 0x0003; the cold helper then reset resident firmware in 0.41 s with bus mastering off throughout; the owner reported the fans back to normal. SIGKILL of the idle owned server: restart, clear and confirmed session within about 1 s. Kernel DART fault lines: 0. One bug was found: TinyGPU leaves its socket file on SIGTERM, so the next start refused. Fixed in 281a664.
- *Stage 3, first run* (build 281a664, -155648-stage3): **not a PASS by the repo rule.** No panic; the supervisor's clear read 0x0007 and read back 0x0003 in 2.4 ms; launchd restarted the job in the same second. One DART event (4 kernel lines, "Ignored") came 53 ms after the kill. The supervisor log had one-second resolution, so its order against the clear could not be shown, and the rule (test/card/kill-client.sh) counts every fault from the kill's second. The card was also left warm, because icudad died with its client and no cold helper ran. Follow-ups: millisecond supervisor timestamps (16385b9), cold helper once at start (68a62cd).
- *Stage 3, second run* (main fdbf98e, -173447-stage3b): **PASS by a reading rule written for this run** (~/icuda-card-logs/scripts/stage3b.sh, outside the repo: a fault fails only if it falls before the kill or after the verified clear). The repo rule in test/card/kill-client.sh counts every fault from the kill's second and would still fail it. Times from the SIGKILL: one DART event (4 lines, "Ignored") at +59.7 ms by `log show` (+32.5 ms by `log stream`; the two sources disagree by about 27 ms); the supervisor saw the death at +66.1 ms and started the clear at +105.1 ms (read 0x0007, read back 0x0003, 2.1 ms). No fault after the clear. launchd restarted the job; the start cold helper found firmware resident and reset it in 0.41 s, leaving the card cold with no client run. Preflight OK, dext instance unchanged.
- *What this shows*: in both runs icudad's death cost one ignored DART event, roughly 30–80 ms after the kill depending on the log source, and in the second run before the supervisor saw the death. There was no storm and no panic, and the service recovered by itself. In neither run did the userspace clear get ahead of that event, which points to the dext fix (Upstream row) or D0 as the only way to remove it; two runs are the whole evidence. Owner's decision (2026-11-23): userspace protection layers are frozen, no new layer unless a card-observed failure needs one.

Phase 1, ownership, first part (branch feat/ownership, 2026-11-20): done on mocks, not yet run on the card.
- **icuda-bmclear** (icudad/bmclear.c) is the one-shot clear on common/tg_conn. It reads PCI_COMMAND, writes it without bit 2 unconditionally, and reads it back. Every step has a deadline. It never starts TinyGPU.app or signals anything, and refuses the real socket without ICUDA_BMCLEAR_REAL_OK=1. Distinct exit codes: 0 off; 3 no connection; 4 queued and never served; 7 still on; others in its header. Busy server: it retries a refused connect until its deadline. Once connected it stays queued and does not reconnect. A connection that is never served exits 4, and its slot stays held until the server reaches it.
- **icuda-supervise** (icudad/supervise.c) is the job launchd keeps. It starts icudad and adds --upstream itself. It runs the clear the moment icudad is gone by anything but exit 0, and once before icudad starts. It passes stops on. After a 100 s stop grace it SIGKILLs a WEDGED icudad and clears.
- **launchd/**: a per-user LaunchAgent template (Aqua session: the server's socket is in the user's DARWIN_USER_TEMP_DIR) and an installer. The installer refuses without its long flag and never runs launchctl. ExitTimeOut 150 > grace 100 + the clear's 34.5 s bound; test-install checks that on the written plist.
- **icudad**:
  - a stop cuts a WEDGED attempt short (tg_conn_set_cut, additive);
  - each wake pipe has one reader (the lost wake-up note: real but about a microsecond wide, so it was not reproduced; fixed by construction, and the reply side's wait now ends on the request side's end, test reply_side_end);
  - the recycle connects the next session before closing the old one. It postpones when the queue slot is taken and forces past ICUDAD_RECYCLE_DEFER_MAX. Every new session is confirmed by a clear before any client (--confirm-start for the first). Clients of an unserved session are refused at once. A stop there exits 3.
- **Tests**:
  - test-bmclear (33 checks);
  - test-install (26);
  - test-own-crash (42: SIGKILL, SIGSEGV and SIGABRT of icudad with bus mastering on; the clear runs within 0 ms and the mock ends 0x0002);
  - owntest's 8 new cases, RED on c9bf8b1 (make test-red-own);
  - test-card-mock stage 3 rehearsal (cases 21-25).
- **Still open within the current protocol** (needs an unmap in the protocol, or a server or dext that serves icudad only):
  - a forced recycle while another process is queued;
  - any process served while icudad is not running (between a crash and the clear, or at a server restart);
  - a dead connection holding the slot.
- **Card**: stage 3 (`--kill-icudad`, docs/card-fault-test.zh-TW.md) is the owner's decision. It triggers the dext bug on purpose, so DART faults are expected between icudad's death and the clear. Run 2026-11-23: first run not a PASS by the repo rule (order unresolved), second run PASS by a reading rule written for that run, still FAIL by the repo rule (see the note of that date). Spawning and supervising the TinyGPU server itself is done (owned-server mode, validated on the card 2026-11-23).

**Card fault test stages 1 and 2 re-run on the new recycle path, 2026-11-22, owner present** (main 0b1dde8; logs ~/icuda-card-logs/icuda-stage/card-fault-20261122-220910-nokill and -220928): both PASS. Stage 2 killed the client mid-decode with bus mastering on (0x0007); icudad cleared to 0x0003 and read it back. The upstream session 2 connected before session 1 closed and was confirmed in 2.5 ms with bus master read back off. Independent read 0x0003, DART fault lines 0, TinyGPU server pid 57296 unchanged. Stage 3 was deferred at the time because a killed supervisor left the clear to the next start; supervised icudad now watches its parent and attempts its own clear when that parent dies.
