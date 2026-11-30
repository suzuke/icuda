# Support matrix

iCuda is an alpha. "Tested" here means it was run on the card with the owner present and the logs were kept. It
does not mean the setup is supported in any wider sense. Everything else is untested: it may work, and nobody has
checked. Paths under `~/icuda-card-logs/` name the run logs on the test machine; they are not in the repository.

Last updated 2026-11-30.

## Tested

| Part | What was tested | Evidence |
|---|---|---|
| Mac | Mac15,9 (MacBook Pro, Apple M3 Max, 16 cores) | [phase0-results.md](phase0-results.md) |
| macOS | 15.5 (24F74) | [phase0-results.md](phase0-results.md); the 2026-11-23 soak in [roadmap.md](roadmap.md) |
| Link | Razer Core X V2 enclosure on the Mac's Thunderbolt/USB4 port, 40 Gb/s | `system_profiler SPThunderboltDataType`, read on the test machine 2026-11-23 (not logged at test time) |
| GPU | NVIDIA GeForce RTX 3060, GA106, PCI device `0x2544` (chip id `0xb76000a1`) | [phase0-results.md](phase0-results.md) |
| GPU firmware | GSP-RM 570.144, every image pinned by SHA-256 (`toolchain/firmware.manifest`) | `libicuda/src/bringup/fw.h` |
| Build toolchain | CUDA 13.0.3 (nvcc V13.0.88) only inside the digest-pinned Docker image; Homebrew LLVM major 23 (23.1.5 measured). The pipeline scripts refuse another major unless `ICUDA_ALLOW_LLVM_MISMATCH=1` (`icb_llvm`, called by `link-llama.sh`, `build-ggml-cuda.sh` and `tinycc`); `make` takes Homebrew's LLVM (`brew --prefix llvm` in `shim/shim.mk`, `/opt/homebrew/opt/llvm` for the fuzz builds in `Makefile`) and does not check the major | `toolchain/pins.env`, `toolchain/lib.sh` (`icb_llvm`), [build.md](build.md) |
| Host driver | TinyGPU.app 1.0.0 (tinygpu_releases `c0d024f9`), dext `org.tinygrad.tinygpu.driver2` | upstream report tinygpu_releases#3 |
| Programs | llama.cpp `llama-simple` and `llama-bench` (`401563f10`) through icudad, linked against iCuda's own libicuda, libicudart and libicublas for sm_86 (card-validated 2026-11-24) | [first-model.zh-TW.md](first-model.zh-TW.md), [bench-results.md](bench-results.md), roadmap.md |
| Models | Qwen2.5-0.5B-Instruct q8_0; Qwen2.5-7B-Instruct Q4_K_M | output matched the CPU reference with iCuda's own build (0.5B 2026-11-20, 7B 2026-11-21); in the 90-minute soak (846 runs, macuda's builds) the output was identical run to run |
| Service | LaunchAgent with an owned TinyGPU server and the cold helper ([launchd/README.md](../launchd/README.md)) | roadmap.md, 2026-11-23 notes |

Measured on that setup: in the 2026-11-23 soak (the optional macuda comparison using `llama-simple` through icudad; machine load not recorded),
0.5B q8 decoded at a median 254.8 t/s and 7B Q4_K_M at 61.9 t/s. With iCuda's own `llama-bench` on a quiet machine
(load under 2), 0.5B q8 was within about 1% of macuda talking to the TinyGPU socket directly (tg128 -0.6%, pp256 -1.0%;
[bench-results.md](bench-results.md)). 7B Q4_K_M on a quiet machine: iCuda through icudad tg128 65.75 t/s against
66.05 for macuda direct (-0.45%; [bench-results.md](bench-results.md), 2026-11-21).

The first card runs of iCuda's own `llama-simple` decoded 32 tokens at an eval of 3.60 ms per token (277 t/s) for 0.5B
q8, 25/25 layers offloaded, and 15.21 ms per token (65.7 t/s) for 7B Q4_K_M, 29/29 layers and 4168 MiB of weights in
VRAM (roadmap.md, notes of 2026-11-20 run 3 and 2026-11-21). In the soak: 0 kernel fault lines, preflight OK at every
10-minute sample, icudad's RSS 25.6 MB to 30.8 MB after warm-up with fds flat at 15 (roadmap.md, phase 2 soak note).

## Known limits on the tested setup

- When icudad dies, the kernel logs one ignored DART fault before any clear. No panic followed it in either stage 3
  run. Removing it needs the dext or server fix reported upstream (tinygpu_releases#3).
- One client at a time. While the LaunchAgent with an owned server is active, every CUDA program has to go through
  icudad. Do not run macuda programs or a second TinyGPU server alongside it.
- **A kernel cannot use host memory.** Memory from `cudaMallocHost`, `malloc` or the stack is not mapped for the
  GPU: `cudaMallocHost` memory comes from `posix_memalign` (`libicuda/src/drv/tinynv.c:1053`), and the runtime
  reports `cudaDevAttrUnifiedAddressing` and `cudaDevAttrCanMapHostMemory` as 0 (`shim/cudart/cudart_api.c:568`).
  `cudaHostAlloc` hands out the same plain host memory (`shim/cudart/cudart.c:568`), and with `cudaHostAllocMapped`
  returns `cudaErrorNotSupported` (`:567`). Only the copy calls reach host memory. cuBLAS checks its matrix pointers
  itself: each must lie in a device allocation (`in_device`, `shim/cublas/cublas.c:252`). The runtime does not check
  a kernel's pointer arguments: the shim copies their bytes as given (`shim/cudart/cudart_api.c:850`) and libicuda
  writes them into the launch's constant buffer (`libicuda/src/exec/launch.c:299`). A kernel given a host address
  therefore uses it as a GPU virtual address. If nothing is mapped there, the GPU should fault; from the code, the
  fault would surface as a sticky `cudaErrorLaunchFailure`, either at a later submit that polls the GSP
  (`libicuda/src/exec/flush.c:316`, `libicuda/src/exec/graph.c:121`) or when the wait for the work gives up after 30
  s (`libicuda/src/exec/timeline.c:358`, `:506`). If the address falls inside a mapped range of the process's GPU
  address space (placed from 0x1000000000 over 2^44 bytes, `libicuda/src/bringup/mmu.c:241`; the program's
  allocations, and libicuda's own kernel images and rings, come from it), the kernel reads or writes that memory
  without any error. None of this was measured on the card. With NVIDIA's runtime a kernel may use page-locked
  memory from `cudaMallocHost` directly; here it may not. This is an iCuda limit.

  Why launches are not checked, as measured on this machine with Homebrew clang 23.1.5 and Apple clang 17. An
  argument's value does not tell a pointer from anything else: a by-value struct or an 8-byte integer can hold a
  number that is also an address inside a `cudaMallocHost` block. The cubin's parameter table gives offsets and sizes
  only: in an sm_86 probe built through `toolchain/tinycc`, every 8-byte parameter carried the same flags, pointer or not. The kernel's
  mangled name does not give the parameter types reliably, because the host compiler and LLVM's demangler number the
  name's back-references differently around vendor types and vendor qualifiers: `void k(__bf16 *, S, S)` mangles as
  `_Z1kPu6__bf161SS0_`, which the demangler reads as `(__bf16*, S, __bf16*)`, and `_Z2r1PFvU8noescapePiEPS_1HS3_`,
  whose last parameter is a by-value struct, is read with that parameter as a pointer.
- `cudaMalloc` memory reads zero. libicuda clears the whole new mapping on the card with the copy engine before the
  call returns, so a program does not see what an earlier client or an earlier allocation left in VRAM (a crashed
  client's leftovers too, by the same path; only a client that exited normally was tested). The cuBLAS split-K
  workspace takes the same path, and so does kernel local memory (the region the driver gives the engine, zeroed
  when it is first set up and each time it grows; since 2026-11-26). Not cleared: the driver's own buffers. When the
  zero cannot finish, because it waits for every launch and copy already queued (up to 30 s a wait), `cudaMalloc`
  fails with one `[icudart] cudaMalloc failed:` line naming that cause, and hands nothing out (docs/audit/D-status.md,
  M6). This protects programs that go through libicuda, not against a client: every client is its own driver and
  reaches the whole card through the socket. On the card on 2026-11-26
  (logs `~/icuda-card-logs/icuda-llmc/20261126-180315`, one run each), with `shim/test/fresh_alloc`: a client filled
  256 MiB with 0x5c and exited; a second client on the old driver read back all 268435456 bytes as 0x5c, and on the
  new one 0 non-zero bytes. `cudaMalloc` took 2.4 ms for 1 GiB and 13.4 ms for 8 GiB before, 31.5 ms and 203.1 ms
  after.
- The pinned Qwen2.5-0.5B-Instruct q8_0 model is fetched into `models/` by `toolchain/fetch-model.sh`; it is
  apache-2.0 and is verified by size and SHA-256 before use. Firmware comes from `toolchain/fetch-firmware.sh`, and
  llama.cpp from `toolchain/fetch-llama.sh`.
- The 2026-11-24 card client was built in the main checkout using `fetch-cuda-headers.sh` with the local pinned
  Docker image, `fetch-llama.sh --from` with a local clone, `fetch-firmware.sh --from` with macuda's local firmware
  copy, and `pipeline.sh`. On 2026-11-30 the from-zero guide ([docs/install.zh-TW.md](install.zh-TW.md); English version [docs/install.md](install.md)) was walked
  from a fresh GitHub clone on the test machine, with the dependencies already installed: the network paths of the
  firmware, model, llama.cpp and stable-diffusion.cpp fetchers ran for real, `pipeline.sh` and `sd.sh` built their
  binaries, and `make gate` ended in `PASS (reduced: ...)` after fixes to four tests that the walk showed failing. The card steps
  were not part of that walk. It has not been walked on a fresh macOS account or machine.
- Kernels are paired by mangled name between the device code (nvcc in the pinned image, Linux arm64) and the host
  code (clang, macOS arm64). The shim looks a kernel up by its exact name, then a static (`_ZL`) name as `_Z`, then
  by demangled name with `long long` read as `long`, and refuses a demangled match that finds two kernels. Measured
  with the pinned nvcc and clang on a probe kernel per type: `int64_t`, `uint64_t`, `off_t`, `ino_t`, `int_fast64_t`
  and `int_least64_t` are `long long` (`unsigned long long`) on macOS and `long` (`unsigned long`) on Linux, which
  the third step pairs. `size_t`, `ptrdiff_t`, `intptr_t`, `time_t` and `intmax_t` mangle the same on both sides.
- `clock_t` is `unsigned long` in device code, as on the macOS host, not `long` as in a stock Linux device compile:
  `toolchain/tinycc` puts `toolchain/device-include` first on nvcc's include path, and its `bits/types/clock_t.h`
  replaces glibc's. A kernel taking `clock_t` then has one name on both sides. Device arithmetic and comparisons on
  `clock_t` are unsigned. Overloads `k(clock_t *)` and `k(uint64_t *)` are one function in device code and fail to
  build (`function "k" has already been defined`); `k(clock_t *)` and `k(unsigned long long *)` build and launch
  their own kernels. `make test` runs only the offline checks of `toolchain/test/clock-t-test.sh` (the nvcc command
  `toolchain/tinycc` prints and the header); the checks that compile with nvcc need Docker and run with
  `make test-clock-t`.
- Three scripts call nvcc directly and do not get `toolchain/device-include`: `toolchain/build-cubins.sh:65`,
  `toolchain/spike-cubin.sh:31` and `toolchain/build-driver-fixtures.sh:50` (the commands of
  `toolchain/driver-fixtures.manifest`). It changes nothing today: no source that `build-cubins.sh` or the fixture
  manifest compiles uses `clock_t`, and all their kernels are `extern "C"`, so no name is mangled.
  `spike-cubin.sh` compiles any file it is given, but writes a bare cubin that no clang host object embeds, so no
  host name is paired with it.
- Known limit: a kernel whose parameters or template arguments include a type whose size or 32-bit sign differs
  between the two has two different names. Measured examples (macOS / Linux): `int_fast16_t` `short` / `long`,
  `int_fast32_t` `int` / `long`, `uint_fast16_t` `unsigned short` / `unsigned long`, `uint_fast32_t`
  `unsigned int` / `unsigned long`, `suseconds_t` `int` / `long`, `dev_t` `int` / `unsigned long`, `mode_t`
  `unsigned short` / `unsigned int`, `nlink_t` `unsigned short` / `unsigned int`, `wint_t` `int` / `unsigned int`,
  `wctype_t`, `fsblkcnt_t` and `fsfilcnt_t` `unsigned int` / `unsigned long`, `speed_t` and `tcflag_t`
  `unsigned long` / `unsigned int`. The list is not complete. Such a kernel fails at launch with "has no device code
  in this process", unless its host name, with `long long` read as `long`, is the device name of another kernel of
  the same file: then the shim launches that kernel. Measured: with `k(int_fast32_t *, int64_t)` beside
  `k(int *, long)`, the host registers `_Z1kPix` for the first, whose device code is `_Z1kPll`, and the launch runs
  `_Z1kPil`, the second kernel's code.
- Known limit: three types have one name on both sides but differ between them, and a kernel that takes one pairs by
  name with no error. `char` is signed on the host and unsigned in device code (`c` on both sides), and so is
  `wchar_t` (`w`, 4 bytes on both). `long double` (`e` on both) is 8 bytes on the host; in device code nvcc warns
  `'long double' is treated as 'double' in device code`, passes a `long double` parameter as `.f64` and steps a
  `long double *` by 8 bytes, but `sizeof(long double)` is 16 there, and `struct { long double a; int b; }` is a
  24-byte parameter aligned to 16 in device code against 16 bytes aligned to 8 on the host.
- `GGML_CUDA_GRAPH_OPT=1` is not supported. It captures CUDA graphs across concurrent streams
  (`ggml-cuda.cu:5688` in the pinned llama.cpp), and the shim refuses a cross-stream capture with
  `cudaErrorNotSupported` (`shim/cudart/graph.c:155`). Leave it unset.

For current builds, run `bash toolchain/build-cubins.sh --install` after fetching the CUDA headers and before
running Make or the pipeline. Run `bash toolchain/build-driver-fixtures.sh` before running the offline driver tests.

## Untested

| Part | Status |
|---|---|
| Other Apple Silicon Macs (M1, M2, M4, other M3 models) | untested; M4 in particular has not been card-tested |
| macOS other than 15.5 (14, other 15.x, 26 Tahoe) | untested |
| Other GA106 device ids (`0x2503`, `0x2504`) | untested. libicuda does not check the PCI device id. It checks the chip architecture on every open (`arch_prefix`, `libicuda/src/bringup/dev.c`). It checks the vendor (`0x10de`) only before a reset at open (`warm_reset`), and a cold Ampere open does not reset by default (`tinynv_dev_start_reset_rule`). The card-test runner, with iCuda's client, stops unless the card is `0x2503`, `0x2504`, `0x2544` (GA106) or `0x2487` (GA104) (`test/card/kill-client.sh`, `chip_of`); only `0x2544` has been run. (iCuda's own D0 dext lists the three GA106 ids, but D0 itself is untested: every card run used TinyGPU's dext.) |
| Other NVIDIA cards (GA102, GA104, Ada AD10x, Blackwell GB20x) | untested. libicuda accepts three architectures (Ampere GA1xx, Ada AD1xx, Blackwell GB2xx: `arch_prefix` and `fw_dir` in `libicuda/src/bringup/dev.c`) and refuses any other; every Ampere chip takes the same ga102 firmware path the tested GA106 does, and Ada and Blackwell have their own pinned images. None of these other cards has been card-tested. |
| Other enclosures and Macs' other ports | untested |
| GSP-RM versions other than 570.144 | refused by the hash pins |
| `test-backend-ops` and `llama-server` (`-np 4`) | run on the card 2026-11-25 (iCuda `4133cc9`, through the resident LaunchAgent): test-backend-ops 20588/20588 on CUDA0 with 7072 cases skipped as not supported by ggml-cuda; llama-server 12/12 requests with 4 concurrent, its default log shows neither the device nor the offload line; a rerun with `-v` shows `using device CUDA0 (GA106 (sm_86))` and `offloaded 25/25 layers to GPU` (logs in ~/icuda-card-logs/icuda-dverify/20261125-212502) |
| `llama-server --cache-ram` (prompt cache in Mac RAM) | run on the card 2026-11-26 (iCuda `db99cd2`, Qwen2.5-7B Q4_K_M, one slot, 3 runs per length; logs `~/icuda-card-logs/icuda-cacheram/20261126-001637`): one generated token per request; a cache hit restored the prompt's KV from Mac RAM at about 2.4–2.7 GB/s (server log times) and took 120 / 385 / 736 ms at 2048 / 8192 / 16384 tokens, against 961 / 4339 / 10082 ms for a full prefill on the card; 9/9 hits, each giving the same token as the full prefill; 0 kernel fault lines |
| llm.c FP32 (`test_gpt2_fp32.cu`, `train_gpt2_fp32.cu`, karpathy/llm.c `f1e2ace6`) | built unmodified with `toolchain/build-llmc.sh` (sm_86); run on the card 2026-11-26 (iCuda `84bb384`, logs `~/icuda-card-logs/icuda-llmc/20261126-180315`): the test passes (logits, loss, gradients and ten steps within its tolerances, no NaN); the trainer ran its default epoch (B=4 T=1024, 74 steps, loss 4.287 to 3.383, val 4.514 to 3.492, median 1105.7 ms per step) and at B=4 T=64 took a median 101.6 ms per step over steps 1-40, against 1929 ms for the Mac CPU `train_gpt2.c` (OpenMP through LLVM's libomp, thread count not recorded, measured at load 6 rising to 16). The earlier run on `6ae82fd` gave NaN everywhere: the program relies on `cudaMalloc` returning zeroed memory, which iCuda did not do until fix/alloc-zero. Its own "overall okay: 1" line passes on NaN, so check for NaN separately |
| stable-diffusion.cpp `sd-cli` (leejet/stable-diffusion.cpp `59c23bce`, macuda's upstream-ggml patch) | built with `toolchain/sd.sh` (sm_86) and run on the card 2026-11-29 (binary build `icuda a2038a7143b3`, GA106, logs `~/icuda-card-logs/icuda-sd/20261129-163337`): SD 1.5 `v1-5-pruned-emaonly`, txt2img, 512x512, 4 steps, euler/discrete, cfg 7, seed 42, `--rng cuda`, one run each, `sd-cli` called directly by a test harness (`examples/sd/run.sh` ran on the card once later that day through `icuda sd`, logs `~/icuda-card-logs/icuda-cli/20261129-210158`, K3: the same PNG, byte for byte). G1 (CUDA graphs on, trace on): rc 0, auto-fit put diffusion, text encoder and VAE on CUDA0, `7 captures recorded 1959 nodes`, generate_image 6.24 s (sampling 4.89 s), 0 error lines. G2 (`GGML_CUDA_DISABLE_GRAPHS=1`, no trace): rc 0, generate_image 4.56 s (sampling 3.43 s). The two PNGs are byte-identical (sha256 `8b9b61fb...`); against the CPU build's image with the same arguments, full-res PSNR 44.51 dB and 8x8-block PSNR 51.53 dB (`tools/sd-compare.py` PASS with the 20 / 16 dB thresholds it had then; it also clears the current 30 / 30 dB). Loaded machine (load about 5): the times are not benchmarks, and G1's include the trace output. **Not run:** other models (SDXL, Flux and the rest), other sizes, step counts, samplers or schedulers, img2img, LoRA, sd-server, fp8 or int8-convrot weights (the patch refuses them), other cards. Two shim paths sd-cli uses have no unit test: a strided copy recorded inside a graph capture (`shim/cudart/graph.c`, `icudart_capture_memcpy2d`) and free-VRAM reporting on a real card (`cudaMemGetInfo`; only its null-device answer is tested) |
| Other programs (whisper.cpp, cuBLAS users) | untested |
| Models other than the two above, and larger contexts | untested (8B–14B are planned for phase 3) |
| Several CUDA processes at the same time | not supported (phase 3) |

## Build targets

| Card family | Pipeline `--arch` | Shim cubins (`SHIM_ARCH`) | On the card |
|---|---|---|---|
| Ampere GA10x | `sm_86` | `sm_86` | tested (GA106) |
| Ada AD10x | `sm_89` | none of its own; `SHIM_ARCH` accepts only `sm_86`, `sm_120` or `multi`, so an Ada build has to set `SHIM_ARCH=sm_86` by hand | untested: no recorded build or run |
| Blackwell GB20x | `sm_120a` | `sm_120` | untested |

Sources: `toolchain/lib.sh` (`icb_arch`), `libicuda/src/drv/arch_compat.h` (architecture to compute 8.6, 8.9, 12.0),
`shim/shim.mk` (`SHIM_ARCH`, `SHIM_CUBIN_ARCHES`). The embedded cubins come from `SHIM_ARCH` alone; the pipeline's
per-ARCH cubin list (`ICB_CUBIN_ARCHES`, `sm_86` for `sm_89`) only picks which cubins its `cubins` step verifies. `multi` builds `sm_86` and `sm_120a` together. The `multi`, `sm_89` and `sm_120a` pipeline builds have
no recorded run ([build.md](build.md)).

- `SHIM_ARCH` defaults to `sm_120` (`shim/shim.mk`), so a build for the tested RTX 3060 must set `SHIM_ARCH=sm_86`.
- `sm_120` is the shim's label (`SHIM_ARCH`, the cubin file names); copy1d, copy2d and gemm are built with
  `-arch=sm_120` and keepalive with `sm_120a` (`toolchain/cubins.manifest`). `sm_120a` is the pipeline's ARCH and
  ggml-cuda's nvcc target.
- sm_90 appears only in driver test fixtures (for example `spike/vecadd.sm90.cubin`,
  `toolchain/driver-fixtures.manifest`) and in `toolchain/spike-cubin.sh`, the fixture tool, which accepts it. It is not an architecture libicuda accepts, and sm_90 code fits none of the
  three families (`libicuda/test/drv/test_arch_compat.c`).

To report a new tested setup, include the Mac model, the macOS build, the enclosure, the GPU's PCI device id,
the card's state before and after from `tools/preflight.sh`, and the program's log.
