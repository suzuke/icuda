# llama-bench on the card, 2026-11-20 (owner present)

Qwen2.5-0.5B q8_0, `llama-bench -ngl 99 -p 256 -n 128 -r 3`, RTX 3060 (GA106), llama.cpp 401563f10 on both sides.
macuda: llama-bench-null, libtinynv 7d3177c, straight on the TinyGPU socket. iCuda: llama-bench `icuda cf5ffb5cbc89`
through icudad --card. Logs: the icuda-bench worktree, logs/macuda-bench-20261120-1734* and logs/card-fault-20261120-17*.
Every run PASS: DART fault lines 0, TinyGPU server pid 57296 unchanged, icudad's clear verified on the iCuda side.

| round | run | load (1 min) | pp256 t/s | tg128 t/s |
|---|---|---|---|---|
| 1 | macuda direct | 3.1 | 16291 ± 462 | 298.7 ± 0.8 |
| 1 | iCuda via icudad | 3.6 | 10991 ± 142 | 198.2 ± 32.6 |
| 1 | macuda's binary via icudad | 5.6 | 9473 ± 258 | 170.5 ± 35.1 |
| 2 | macuda direct | 8.6 | 9857 ± 1543 | 151.2 ± 7.5 |
| 2 | iCuda via icudad | 14.1 | 9752 ± 2194 | 166.9 ± 17.9 |
| 2 | macuda's binary via icudad | 17.0 | 9410 ± 581 | 175.3 ± 14.5 |

Reading:
- The machine's load rose from 3 to 36 during the sequence (another user's work); round 2 is not usable for comparison, and even macuda direct halved in it.
- Round 1: iCuda's driver through icudad (198) and macuda's driver through icudad (170) are close, and both far below macuda direct (299). So the gap is the proxy, not iCuda's driver: about 1.7 ms more per generated token (3.35 ms → 5.0 ms), with a large spread (± 33), which points at scheduling of icudad's forwarding threads.
- That contradicts phase 0/1a's estimate (+1-3 us per sync call, 0.04-0.36% per token), which counted too few round trips per token. Needs: a count of synchronous round trips per token (MMIO reads such as fence and semaphore polls), and a quiet-machine rerun.
- Next: rerun round 1 on a quiet machine, alternating, 3 times; then the performance work in the roadmap (single-threaded event loop in icudad; fewer synchronous MMIO reads on the hot path, e.g. fence reads from host memory instead of through the socket).

## Correction (same day, after the hot-path analysis on perf/icudad-hotpath)

The reading above ("icudad's forwarding costs about a third of decode speed") is not supported. A token issues at most ~9 synchronous round trips and ~45 posted writes (submit.c fence announce per batch; graph replay one fence per token; semaphore waits poll host memory). At +10.7 us per sync round trip through icudad (mock, quiet machine) that is at most ~0.1 ms per token, not 1.7 ms. iCuda's own llama-simple through the same icudad decoded at 3.60 ms per token (eval 277 t/s) in the first-model PASS run. The most likely cause of round 1's gap is load: the 1-minute load average lags, and the runnable thread count rose across round 1 (estimated ~5, ~10, ~16); llama-bench defaults to -t 12 with --poll 50, so icudad's threads compete with 12 spinners (on mocks, icudad at utility QoS costs +15.5 ms per token under 12 spinners). Consequence for phase 1: the launchd plist must give icudad ProcessType Interactive, never Background. To be confirmed on the card at load < 2 with ICUDAD_STATS=1 (sync per token and in-icudad p50/p99), alternating macuda direct, macuda via icudad and iCuda via icudad, three times each.

## Rerun on a quiet machine, 2026-11-21 (owner present)

Same model and parameters; iCuda's llama-bench `icuda 57c3efaa6ade` (perf/icudad-hotpath, merged). Every run started at 1-minute load < 2 (1.52-1.96), after a stray 100%-CPU test probe left over from an earlier verifier (running 32 h, so through all of 2026-11-20's runs) and an orphaned `log stream` were stopped. Logs: the icuda-perf worktree, logs/*20261121-12*, *-13*. All 9 PASS; DART fault lines 0; TinyGPU server pid unchanged; icudad's clear verified.

| round | macuda direct pp256 / tg128 | macuda's binary via icudad | iCuda via icudad |
|---|---|---|---|
| 1 | 16634 ± 262 / 302.6 ± 2.6 | 16588 ± 236 / 300.8 ± 0.9 | 16623 ± 150 / 301.5 ± 0.5 |
| 2 | 16734 ± 282 / 303.8 ± 1.3 | 16684 ± 192 / 299.5 ± 1.6 | 16446 ± 241 / 299.9 ± 1.6 |
| 3 | 16657 ± 217 / 302.4 ± 3.9 | 16702 ± 231 / 301.3 ± 1.7 | 16477 ± 179 / 302.3 ± 1.0 |
| mean | 16675 / 302.9 | 16658 / 300.5 | 16515 / 301.2 |

- iCuda through icudad is level with macuda direct: tg128 -0.6% (301.2 vs 302.9), pp256 -1.0%, both inside the run-to-run spread. The proxy costs about 0.8% of tg128 (macuda's own binary, direct vs via icudad).
- ICUDAD_STATS during tg128: about 1,900 sync MMIO reads and 730 posted writes per 270 ms window (~23 sync reads per token at 300 t/s, more than the static estimate of ~9); in-icudad time p50 13.5 us, p99 18.5-22.5 us. They overlap GPU work, so they barely show in throughput.
- 2026-11-20's gap was the machine (load rising across round 1, plus the stray probe), not icudad.

## Qwen2.5-7B-Instruct Q4_K_M, 2026-11-21 (owner present)

Same parameters (`-ngl 99 -p 256 -n 128 -r 3`), same binaries as the 0.5B rerun, every run at load < 2. All 9 PASS, DART 0, server pid unchanged.

| round | macuda direct pp256 / tg128 | macuda's binary via icudad | iCuda via icudad |
|---|---|---|---|
| 1 | 2156.3 ± 4.1 / 65.92 ± 0.16 | 2163.1 ± 2.2 / 65.62 ± 0.20 | 2164.4 ± 6.6 / 65.81 ± 0.10 |
| 2 | 2173.1 ± 12.0 / 66.14 ± 0.04 | 2169.4 ± 4.2 / 65.75 ± 0.14 | 2165.1 ± 8.5 / 65.72 ± 0.17 |
| 3 | 2160.4 ± 2.2 / 66.08 ± 0.01 | 2168.4 ± 5.5 / 65.54 ± 0.19 | 2157.3 ± 10.2 / 65.73 ± 0.11 |
| mean | 2163.3 / 66.05 | 2166.9 / 65.64 | 2162.3 / 65.75 |

iCuda through icudad vs macuda direct: tg128 -0.45%, pp256 -0.05%. The proxy's share (macuda direct vs via icudad) is -0.6% of tg128, as with 0.5B.

## Card against the Mac's Metal, Qwen2.5-7B-Instruct Q4_K_M, 2026-11-28 (loaded machine)

Same model file and same arguments (`-r 3 -p 2048,8192,16384 -n 128 -fa 1`), both at `nice 19`, run in the order
C1 M1 C2 M2, never at the same time. The llama.cpp builds differ: the card binary is `401563f10` (iCuda's pin), the
Metal binary is an older build, `fb7e281b2`, 1549 commits behind (its stdout names it), so part of any difference
may be llama.cpp itself.
Card: iCuda 224aaa6 through icudad on the GA106 (RTX 3060). Metal: the M3 Max's own GPU (`MTL,BLAS`, 12 threads).
The machine was shared and busy the whole time (a virtual machine and CI jobs of another project); a 12-hour wait for
load under 2 did not get one, and the owner accepted a loaded measurement. Load average (1 min) at the start and end
of each run: C1 13.7 to 13.8, M1 12.6 to 33.9, C2 29.4 to 25.1, M2 23.7 to 32.4. All card runs valid (preflight OK,
pids unchanged, 0 kernel lines). Logs: `~/icuda-card-logs/icuda-bench/20261128-093236/`.

| test (t/s) | card C1 | card C2 | Metal M1 | Metal M2 | card / Metal |
|---|---|---|---|---|---|
| pp2048 | 2320.5 ± 7.1 | 2300.9 ± 14.0 | 798.7 ± 5.6 | 551.0 ± 6.2 | 2.9 to 4.2 |
| pp8192 | 2018.1 ± 1.9 | 2001.1 ± 3.1 | 610.0 ± 2.6 | 488.5 ± 5.0 | 3.3 to 4.1 |
| pp16384 | 1707.5 ± 17.7 | 1703.5 ± 8.3 | 397.0 ± 50.9 | 392.9 ± 13.6 | 4.3 |
| tg128 | 59.70 ± 0.82 | 50.19 ± 2.17 | 32.35 ± 2.03 | 37.40 ± 1.42 | 1.3 to 1.8 |

- Prefill: the card is about 3 to 4 times faster, and its numbers barely moved between the two runs (under 1%) while
  the load doubled.
- Decode: the card was ahead in these runs. That is a loaded-machine result and says nothing about a quiet
  machine: there is no quiet-machine Metal figure. The earlier Metal figure (14.9 ms per token, about 67 t/s,
  roadmap.md, 2026-11-25) was itself taken at load 5 to 11 with the same `fb7e281b2` build, and the card's
  quiet-machine 65.75 t/s (table above) used `-p 256` without `-fa 1`. Against those, the card here is 9% and 24%
  lower and Metal 52% and 44% lower; neither pair is a like-for-like comparison.
- Not shown: why Metal was slower here than on 2026-11-25. The load was higher during the Metal runs (and the Metal
  run itself may add to the load figure), so the two sides did not see the same load; this is not a controlled
  comparison of sensitivity to load.

Metal again with the same llama.cpp as the card (M3, M4, about 40 minutes after M2): a llama-bench built from iCuda's
pinned `401563f10` (cmake Release, `GGML_METAL=ON`; stdout says `build: 401563f10`), same arguments. Load average
(1 min) at the start and end: M3 10.4 to 58.4, M4 50.9 to 40.8, so higher than in any card run.

| test (t/s) | Metal M3 | Metal M4 | card (C1, C2) / Metal (M3, M4) |
|---|---|---|---|
| pp2048 | 794.9 ± 26.6 | 465.9 ± 1.8 | 2.9 to 5.0 |
| pp8192 | 566.0 ± 48.0 | 412.1 ± 6.3 | 3.5 to 4.9 |
| pp16384 | 308.4 ± 39.8 | 376.0 ± 6.1 | 4.5 to 5.5 |
| tg128 | 33.92 ± 0.19 | 38.87 ± 0.65 | 1.3 to 1.8 |

The same-commit build gives numbers in the range of the older build's (M1, M2), so the llama.cpp version is not what
separates the card from Metal here; the load moves Metal's numbers more than the version does. The card runs were not
repeated alongside M3 and M4, and the load was higher for Metal, so this is still not a controlled comparison. What it
supports: on this busy machine, prefill on the card was about 3 to 5 times Metal's. A quiet-machine pair is still open.

## Policy from here
The proxy's cost is settled (about 0.5-0.8% of tg128 on both models), so "macuda via icudad" is dropped from routine runs; it comes back only after a change to icudad or its launchd QoS. Routine: iCuda alone against its own recorded numbers (these tables), to catch regressions; after a hot-path change or a new model, iCuda and macuda direct. Once iCuda replaces macuda, macuda drops out and iCuda's history is the baseline.

## Where the logs are
All card-run logs moved 2026-11-21 to `~/icuda-card-logs/<worktree>/` (for example `~/icuda-card-logs/icuda-perf/card-fault-20261121-130058-bench`); the worktree paths quoted above are their old locations. The card scripts write there by default from now on (`ICUDA_CARD_LOGS` overrides). Untracked, never in git: the record-boot trace there holds the VBIOS and the GPU UUID.
