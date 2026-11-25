# Support Matrix

Last updated: 2026-11-25

## Tested Configuration

The following combination has been validated end-to-end (boot, model decode, soak test, fault injection):

| Component | Tested | Notes |
|---|---|---|
| **GPU** | NVIDIA RTX 3060 (GA106, sm_86) | Chip id 0xb76000a1 |
| **Mac** | Mac15,9 (Apple M3 Max, 16 cores) | Apple Silicon |
| **macOS** | 15.5 (24F74) | Sequoia |
| **eGPU enclosure** | Razer Core X V2 | Thunderbolt 3/4 |
| **GSP firmware** | gsp-570.144.bin | From linux-firmware, verified by hash |
| **CUDA Toolkit** | 13.0.3 (container only) | Never installed on the host |
| **llama.cpp** | 401563f10 | Pinned in toolchain/pins.env |
| **LLVM (Homebrew)** | 23.x (measured 23.1.5) | For libFuzzer and sanitizers |

## Validated Models

| Model | Quant | Layers offloaded | VRAM | Eval speed | Reference match |
|---|---|---|---|---|---|
| Qwen2.5-0.5B | q8_0 | 25/25 | — | 277 t/s (eval), 301 t/s (tg128) | ✅ byte-identical to CPU |
| Qwen2.5-7B-Instruct | Q4_K_M | 29/29 | 4168 MiB | 65.7 t/s (tg128) | ✅ byte-identical to CPU |

Quiet-machine comparison vs macuda direct: 0.5B −0.6%, 7B −0.5% (docs/bench-results.md).

## Soak Test

846 consecutive runs (705 × 0.5B q8 + 141 × 7B q4), 2026-11-23, 90 minutes:
- 0 kernel fault lines
- Greedy output byte-identical within each model
- icudad RSS 25.6 → 30.8 MiB, fds flat at 15
- Preflight OK at every 10-minute sample

## Accepted Device IDs

From docs/first-model.zh-TW.md:

| Device ID | Chip |
|---|---|
| 0x2503 | GA106 |
| 0x2504 | GA106 |
| 0x2544 | GA106 |
| 0x2487 | GA104 |

## Expected Compatible (Not Card-Tested)

| Component | Status |
|---|---|
| **Apple Silicon** | M1/M2/M3/M4 families (Thunderbolt 3/4) |
| **GA10x** (Ampere) | GA104 device id 0x2487 is accepted; other GA10x untested |
| **Ada / sm_90** | Firmware pinned, cubins buildable, not card-tested |
| **Blackwell / sm_120a** | Firmware pinned, default SHIM_ARCH, not card-tested |
| **Other eGPU enclosures** | Any Thunderbolt 3/4 enclosure should work; only Razer Core X V2 tested |
| **macOS 14 (Sonoma)** | Not tested |
| **macOS 16 (Tahoe)** | Not tested |

## Build Architectures

| Arch | Cubins | Card-tested |
|---|---|---|
| sm_86 (Ampere) | ✅ built, in manifest | ✅ |
| sm_120 (Blackwell) | ✅ built, in manifest | ❌ |
| sm_90 (Ada) | test fixture only | ❌ |

## Software Requirements

See docs/install.zh-TW.md for the full installation guide.

- macOS on Apple Silicon with Thunderbolt 3 or 4
- Xcode Command Line Tools
- Homebrew LLVM 23+ (for sanitizers and fuzzing)
- Docker (for CUDA toolkit container builds; `--pull=never`, `--network=none` with pinned digest)
- No NVIDIA driver or CUDA Toolkit installed on the host
