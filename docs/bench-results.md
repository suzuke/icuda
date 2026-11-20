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
