# Support matrix

iCuda is a pre-alpha. "Tested" here means it was run on the card with the owner present and the logs were kept. It
does not mean the setup is supported in any wider sense. Everything else is untested: it may work, and nobody has
checked.

Last updated 2026-11-24.

## Tested

| Part | What was tested | Evidence |
|---|---|---|
| Mac | Mac15,9 (MacBook Pro, Apple M3 Max, 16 cores) | [phase0-results.md](phase0-results.md) |
| macOS | 15.5 (24F74) | [phase0-results.md](phase0-results.md); the 2026-11-23 soak in [roadmap.md](roadmap.md) |
| Link | Razer Core X V2 enclosure on the Mac's Thunderbolt/USB4 port, 40 Gb/s | `system_profiler SPThunderboltDataType`, read on the test machine 2026-11-23 (not logged at test time) |
| GPU | NVIDIA GeForce RTX 3060, GA106, PCI device `0x2544` (chip id `0xb76000a1`) | [phase0-results.md](phase0-results.md) |
| GPU firmware | GSP-RM 570.144, every image pinned by SHA-256 (`toolchain/firmware.manifest`) | `libicuda/src/bringup/fw.h` |
| Host driver | TinyGPU.app 1.0.0 (tinygpu_releases `c0d024f9`), dext `org.tinygrad.tinygpu.driver2` | upstream report tinygpu_releases#3 |
| Programs | llama.cpp `llama-simple` and `llama-bench` (`401563f10`) through icudad, linked against iCuda's own libicuda, libicudart and libicublas for sm_86 (card-validated 2026-11-24) | [first-model.zh-TW.md](first-model.zh-TW.md), [bench-results.md](bench-results.md), roadmap.md |
| Models | Qwen2.5-0.5B-Instruct q8_0; Qwen2.5-7B-Instruct Q4_K_M | output matched the CPU reference with iCuda's own build (0.5B 2026-11-20, 7B 2026-11-21); in the 90-minute soak (846 runs, macuda's builds) the output was identical run to run |
| Service | LaunchAgent with an owned TinyGPU server and the cold helper ([launchd/README.md](../launchd/README.md)) | roadmap.md, 2026-11-23 notes |

Measured on that setup: in the 2026-11-23 soak (the optional macuda comparison using `llama-simple` through icudad; machine load not recorded),
0.5B q8 decoded at a median 254.8 t/s and 7B Q4_K_M at 61.9 t/s. With iCuda's own `llama-bench` on a quiet machine
(load under 2), 0.5B q8 was within about 1% of macuda talking to the TinyGPU socket directly (tg128 -0.6%, pp256 -1.0%;
[bench-results.md](bench-results.md)).

## Known limits on the tested setup

- When icudad dies, the kernel logs one ignored DART fault before any clear. No panic followed it in either stage 3
  run. Removing it needs the dext or server fix reported upstream (tinygpu_releases#3).
- One client at a time. While the LaunchAgent with an owned server is active, every CUDA program has to go through
  icudad. Do not run macuda programs or a second TinyGPU server alongside it.
- The pinned Qwen2.5-0.5B-Instruct q8_0 model is fetched into `models/` by `toolchain/fetch-model.sh`; it is
  apache-2.0 and is verified by size and SHA-256 before use. Firmware comes from `toolchain/fetch-firmware.sh`, and
  llama.cpp from `toolchain/fetch-llama.sh`.
- The 2026-11-24 card client was built in the main checkout using `fetch-cuda-headers.sh` with the local pinned
  Docker image, `fetch-llama.sh --from` with a local clone, `fetch-firmware.sh --from` with macuda's local firmware
  copy, and `pipeline.sh`. The network paths of all three fetchers (firmware, llama.cpp and model) remain
  untested. The from-zero guide ([docs/install.zh-TW.md](install.zh-TW.md)) has been validated in a clean clone on the
  test machine (setup, make, gate, pipeline build steps); it has not been walked on a fresh macOS account or machine.

For current builds, run `bash toolchain/build-cubins.sh --install` after fetching the CUDA headers and before
running Make or the pipeline. Run `bash toolchain/build-driver-fixtures.sh` before running the offline driver tests.

## Untested

| Part | Status |
|---|---|
| Other Apple Silicon Macs (M1, M2, M4, other M3 models) | untested; M4 in particular has not been card-tested |
| macOS other than 15.5 (other 15.x, 26) | untested |
| Other GA106 device ids (`0x2503`, `0x2504`) | untested. libicuda checks the vendor (`0x10de`) and the chip architecture, not the PCI device id. (iCuda's own D0 dext lists them, but D0 itself is untested: every card run used TinyGPU's dext.) |
| Other NVIDIA cards (GA102, GA104, Ada AD10x, Blackwell GB20x) | untested. libicuda accepts three architectures (Ampere GA1xx, Ada AD1xx, Blackwell GB2xx: `libicuda/src/bringup/dev.c:89-99`) and refuses any other; every Ampere chip takes the same ga102 firmware path the tested GA106 does, and Ada and Blackwell have their own pinned images. None of these other cards has been card-tested. |
| Other enclosures and Macs' other ports | untested |
| GSP-RM versions other than 570.144 | refused by the hash pins |
| Programs other than llama-simple and llama-bench (llama-server, whisper.cpp, cuBLAS users) | untested |
| Models other than the two above, and larger contexts | untested (8B–14B are planned for phase 3) |
| Several CUDA processes at the same time | not supported (phase 3) |

To report a new tested setup, include the Mac model, the macOS build, the enclosure, the GPU's PCI device id,
the card's state before and after from `tools/preflight.sh`, and the program's log.
