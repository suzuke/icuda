# llama-bench on iCuda

Benchmark llama.cpp inference through iCuda on an NVIDIA eGPU connected via Thunderbolt.

## Prerequisites

- iCuda built with `toolchain/pipeline.sh` (produces `build/first-model/sm_86/bin/llama-bench`)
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
| `MODEL` | `$ICUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf` | GGUF model to benchmark |
| `TINYNV_SOCKET` | `~/Library/Application Support/icuda/icudad.sock` | icudad socket path |
| `TINYNV_FW_DIR` | `$ICUDA/build/firmware` | Firmware image directory |
| `REPS` | `3` | Repetitions per test |

All extra arguments are forwarded to `llama-bench`. For example:

```sh
examples/llama-bench/run.sh -p 256,512,1024 -n 64,128,256
```

## Reference results

Hardware: Mac15,9 (M3 Max) + RTX 3060 (GA106) + Razer Core X V2, Thunderbolt 4 x4 gen3.

### Qwen2.5-0.5B-Instruct Q8_0 (638.7 MiB, 630M params)

| Test | Tokens/s |
|---|---|
| pp512 (prompt processing) | 12,398 ± 876 |
| tg128 (text generation) | 294 ± 3 |

Measured 2026-11-25 at commit aa99288, 3 repetitions. The tg128 figure aligns with the
18-hour soak test median of 254.8 t/s (end-to-end including prompt processing).

## Notes

- `run.sh` runs at `nice 19` to avoid disturbing the system.
- The GPU boots cold on each invocation (firmware load + GSP-RM init), adding ~5 s startup.
- Prompt processing (pp) is compute-bound on the GPU; text generation (tg) is
  memory-bandwidth-bound and limited by the Thunderbolt link for small models.
