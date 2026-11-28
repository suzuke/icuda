# llama-bench on iCuda

Benchmark llama.cpp inference through iCuda on an NVIDIA eGPU connected via Thunderbolt.

## Prerequisites

- llama.cpp built through iCuda for the card, as in [docs/install.zh-TW.md](../../docs/install.zh-TW.md), section 8:
  the three iCuda libraries built with `SHIM_ARCH=sm_86` into `build/sm86`, then `toolchain/pipeline.sh --arch sm_86`
  with `ICUDA_LIB_DIR=$PWD/build/sm86`. It produces `build/cuda/sm_86/bin/llama-bench` (`ICUDA_OUT` moves the
  `build/cuda` part; `LLAMA_BENCH` points `run.sh` at another binary). Build the libraries from the checkout you run:
  archives from before merge `79e52ad` do not zero fresh device memory.
- icudad running via LaunchAgent (or manually)
- A GGUF model file (default: `models/qwen2.5-0.5b-instruct-q8_0.gguf`)
- GPU connected and powered on

## Quick start

```sh
examples/llama-bench/run.sh
```

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `ICUDA` | repo root | iCuda checkout path |
| `LLAMA_BENCH` | `$ICUDA/build/cuda/sm_86/bin/llama-bench` | llama-bench binary to run |
| `MODEL` | `$ICUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf` | GGUF model to benchmark |
| `TINYNV_SOCKET` | `~/Library/Application Support/icuda/icudad.sock` | icudad socket path |
| `TINYNV_FW_DIR` | `$ICUDA/build/firmware` | Firmware image directory |
| `REPS` | `3` | Repetitions per test |
| `TINYGPU_APP` | `/Applications/TinyGPU.app/Contents/MacOS/TinyGPU` | TinyGPU binary the client may use to reach the card |

All extra arguments are forwarded to `llama-bench`. For example:

```sh
examples/llama-bench/run.sh -p 256,512,1024 -n 64,128,256
```

## Reference results

Hardware: Mac15,9 (M3 Max) + RTX 3060 (GA106) + Razer Core X V2, Thunderbolt 4 x4 gen3.

### Qwen2.5-0.5B-Instruct Q8_0 (638.7 MiB, 630M params)

| Test | Run 1 | Run 2 |
|---|---|---|
| pp512 (prompt processing) | 20,133 ± 1,001 | 20,611 ± 705 |
| tg128 (text generation) | 180.7 ± 3.3 | 216.9 ± 13.1 |

Measured 2026-11-28 at iCuda 224aaa6 (clean tree; the binary carries `icuda 224aaa6244d2`; everything rebuilt, including
`libggml-cuda.a`), through the resident LaunchAgent, with `examples/llama-bench/run.sh` and no arguments: 3 repetitions
per test (`REPS=3`), 2 runs back to back, each a fresh process. The "±" is llama-bench's standard deviation over the 3
repetitions of one run. The machine was shared and busy: load average 11.7 to 14.7 at the start and end of the two runs,
against the under 2 of the quiet-machine measurements in [docs/support.md](../../docs/support.md). A 12-hour wait for a
quiet machine did not get one, so these are loaded-machine numbers: the two runs differ by 2% in pp512 and by 20% in
tg128, so read tg128 as a range, not as a point. Logs, rules and the harness:
`~/icuda-card-logs/icuda-bench/20261128-093236/` (A1, A2). A card against Metal comparison from the same session is in
[docs/bench-results.md](../../docs/bench-results.md).

Earlier references. 2026-11-27 at a73f0a8, same command, load about 11: pp512 16,559 ± 1,279 and 18,799 ± 431, tg128
128.2 ± 11.2 and 235.7 ± 10.6 (`~/icuda-card-logs/icuda-llamabench/20261127-005933/`). 2026-11-25 at aa99288, one run,
load not recorded: pp512 12,398 ± 876, tg128 294 ± 3. The differences between these dates do not isolate any code
change: the load differs each time.

For the soak of 2026-11-23, see [docs/roadmap.md](../../docs/roadmap.md): 90 minutes, macuda's `llama-simple`
clients, a median of 254.8 t/s for this model, end to end including prompt processing. That is a different client and a
different measure from tg128 here.

## Notes

- `run.sh` runs at `nice 19` to avoid disturbing the system.
- The GPU boots cold on each invocation (firmware load + GSP-RM init), adding ~5 s startup.
- Prompt processing (pp) is compute-bound on the GPU; text generation (tg) is
  memory-bandwidth-bound and limited by the Thunderbolt link for small models.
