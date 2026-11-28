# NVIDIA cuda-samples on iCuda: offline build triage

How many of NVIDIA's own CUDA samples build unmodified with the iCuda toolchain for the RTX 3060 (sm_86), measured
offline, with no GPU, and then what the built ones did on the card (2026-11-28, build c454a3bca902, 28 samples, one
run each; logs and the classification: `~/icuda-card-logs/icuda-samples/20261128-145413`, `RESULT.md`). The offline
counts are from build 75906e72ec78; the 23 samples it newly builds have not been run on the card.

## Result

| Outcome | Samples |
|---|---|
| Sample directories in the checkout (each with an `add_executable`) | 197 |
| Bucket B: out of scope (needs something other than the CUDA runtime and cuBLAS, or a window, or two GPUs) | 105 |
| Bucket A: candidates (CUDA runtime and/or cuBLAS only, headless) | 92 |
| A: built (compiled and linked) | 54 |
| A: compile error | 6 |
| A: link error | 32 |
| Built, null-device run: exit 0 | 20 |
| Built, null-device run: exit 1 or 255 (failed self-check, expected on the null device) | 31 (29 exit 1; `simpleOccupancy` and `LargeKernelParameter` exit 255) |
| Built, null-device run: exit 2 (EXIT_WAIVED) | 3 (`simpleAWBarrier`, `reductionMultiBlockCG`: no cooperative launch; `conjugateGradientMultiBlockCG`: no managed memory) |
| Built, device code references `vprintf` or `__assertfail` | 3 (`simpleCooperativeGroups`, `simplePrintf`, `simpleAssert`) |
| Run on the card (28 of the 31 samples built by c454a3bca902; the 23 built since are not yet run) | 28, all runs clean (preflight, pids, kernel log, no error lines) |
| Card: passed the sample's own check, rc 0 | 22 |
| Card: ran, rc 0, the sample has no check of its result | 2 (`binaryPartitionCG`, `template`) |
| Card: waived by the sample, rc 2 (no cooperative launch) | 2 (`simpleAWBarrier`, `reductionMultiBlockCG`) |
| Card: rc 0 without doing its work | 2 (`clock`: the launch failed; `simpleZeroCopy`: no launch) |
| Card: not run, deliberately | 3 (`simpleCooperativeGroups`, `simplePrintf`, `simpleAssert`) |

So 54 of 197 samples, and 54 of the 92 candidates, build unmodified. Before the shim exported `cudaGetErrorName` the
count was 2 (`vectorAdd`, `simpleCooperativeGroups`). Adding that one entry point built exactly the 29 samples for
which it was the only missing symbol:

- 0_Introduction: `clock`, `fp16ScalarProduct`, `mergeSort`, `simpleAssert`, `simpleAtomicIntrinsics`,
  `simpleAWBarrier`, `simplePrintf`, `simpleTemplates`, `simpleVoteIntrinsics`, `simpleZeroCopy`, `template`
- 2_Concepts_and_Techniques: `eigenvalues`, `histogram`, `inlinePTX`, `MC_EstimatePiInlineP`,
  `MC_SingleAsianOptionP`, `reduction`, `reductionMultiBlockCG`, `scalarProd`, `scan`, `sortingNetworks`
- 3_CUDA_Features: `binaryPartitionCG`, `warpAggregatedAtomicsCG`
- 5_Domain_Specific: `BlackScholes`, `dwtHaar1D`, `dxtc`, `fastWalshTransform`, `SobolQRNG`
- 6_Performance: `alignedTypes`

`cudaEventCreate`, `cudaEventElapsedTime`, `cudaStreamCreate`, `cudaDriverGetVersion`, `cudaMemcpyToSymbol` and
`cudaMemcpyFromSymbol` then built 23 more (31 to 54):

- 0_Introduction: `simpleHyperQ`, `simpleMultiCopy`, `simpleMultiGPU`, `simpleOccupancy`, `simpleStreams`
- 1_Utilities: `deviceQuery`
- 2_Concepts_and_Techniques: `convolutionSeparable`, `radixSortThrust`, `segmentationTreeThrust`, `shfl_scan`,
  `threadFenceReduction`
- 3_CUDA_Features: `bf16TensorCoreGemm`, `cudaTensorCoreGemm`, `dmmaTensorCoreGemm`, `immaTensorCoreGemm`,
  `tf32TensorCoreGemm`
- 4_CUDA_Libraries: `conjugateGradientMultiBlockCG`, `matrixMulCUBLAS`
- 5_Domain_Specific: `binomialOptions`, `FDTD3d`, `quasirandomGenerator`
- 6_Performance: `LargeKernelParameter`, `transpose`

None of the 23 has `vprintf` or `__assertfail` in its device code (the method of step 4 below; `deviceQuery` and
`matrixMulCUBLAS` have no device code of their own). Only `conjugateGradientMultiBlockCG` uses cooperative launch
(`cudaLaunchCooperativeKernel`), and it waives before reaching it. The two Thrust samples call `cudaLaunchKernelExC`
for ordinary launches: nothing under the toolchain's `include/cccl` (Thrust and CUB) names
`cudaLaunchAttributeCooperative` or `cudaLaunchCooperativeKernel`, and neither null run logged a cooperative refusal.

All 54 start on the null device and run to their exit without a crash or a timeout. Kernels do not execute there, so
an exit 0 says nothing about results. Several samples exit 0 after a failed check, and some never check. The "pass
criterion on hardware" column says what counts as a pass for each one.

Things the null-device runs show that matter for the card:

- **`clock` launches nothing.** Its kernel takes a `clock_t *`. That type is `long` in the device code nvcc compiles
  on Linux (`_Z14timedReductionPKfPfPl`) and `unsigned long` in the macOS host code
  (`_ZL14timedReductionPKfPfPm`). The shim cannot match the two names, and `cudaLaunch` reports "has no device code
  in this process". The sample checks no launch error and exits 0. `simpleHyperQ` has the same mismatch
  (`_Z8kernel_APmm`, a `clock_t` parameter): none of its 3 kernels resolves, and it exits 1.
- **Four samples waive by design, and will on the card too.** The shim reports `cudaDevAttrCooperativeLaunch` 0, so
  `simpleAWBarrier` and `reductionMultiBlockCG` exit 2. It reports no managed memory, so
  `conjugateGradientMultiBlockCG` prints `Unified Memory not supported on this device` and exits 2. It reports
  `cudaDevAttrCanMapHostMemory` 0, so `simpleZeroCopy` exits 0 before any launch.
- **`simpleAssert` tests nothing on macOS.** It exits 0 on `uname` "Darwin" before its first CUDA call.
- **`eigenvalues` stops at a launch with a zero grid.** The grid size comes from a device result, which is 0 on the
  null device, and the shim refuses the launch (`invalid configuration argument`). On the card this path depends on
  real results.

Why the other candidates fail:

- **Link errors (32).** Every one is a runtime or cuBLAS entry point that the shim does not export. The linker reported
  no other undefined symbol. The most common missing symbols, with the number of samples each one blocks:
  - `cudaCreateChannelDesc` and `cudaCreateTextureObject` (11 each).
  - `cudaFreeArray` (8), `cudaDestroyTextureObject` (7) and `cudaMallocArray` (6).
  - Graph construction: `cudaGraphCreate` (5) and `cudaGraphAddKernelNode` (4).
  - `cudaDeviceSetLimit`, `cudaMemcpy2D` and `cudaMemcpyToArray` (3 each).
  - `cudaProfilerStart` and `cudaProfilerStop` (2 each), the only missing symbols of `matrixMul`; `asyncAPI` also
    lacks `cudaEventQuery`.
  - One sample each lacks only `cudaStreamAddCallback` (`simpleCallback`), `cudaDeviceGetP2PAttribute`
    (`topologyQuery`), `cudaDeviceSetLimit` (`newdelete`), `cudaDeviceDisablePeerAccess` (`p2pBandwidthLatencyTest`)
    or `cublasDgetrfBatched` (`simpleCUBLAS_LU`).

  The full list per sample is in the table below.

  cuBLAS entry points missing:
  - `cublasSetVector`, `cublasGetVector` and `cublasSetMatrix`
  - `cublasDgemm_v2`, `cublasDgemmBatched` and `cublasDgetrfBatched`
  - the cublasXt API
- **Compile errors (6).** Five are the dynamic-parallelism samples (`cdp*`). nvcc refuses them: "kernel launch from
  `__device__` or `__global__` functions requires separate compilation mode". tinycc compiles each `.cu` as a whole
  program, with no `-rdc` and no device link against `cudadevrt`. The sixth, `globalToShmemAsyncCopy`, fails in
  clang's host pass with "initialization is not supported for `__shared__` variables". That is a difference between
  clang's CUDA host mode and nvcc, and no header can work around it.

Bucket B (105) by what the samples need. A sample counts once under every group that applies, so the groups overlap:
- 35: the driver API, NVRTC, libNVVM or nvJitLink
- 35: a window or graphics API (OpenGL/GLUT, OpenGL ES, EGL, X11, Vulkan, Direct3D)
- 12: Tegra only
- cuFFT 8, cuSPARSE 8, cuRAND's host library 7, NPP 6, cuSOLVER 5, NvSci 5, cuDLA 5 and FreeImage 5
- two GPUs 6, OpenMP 4, multi-process IPC 3, nvJPEG 2, MPI 1, and Linux-only HMM 1

Each row of the table gives the specific reason.

## Pinned source

- NVIDIA/cuda-samples, tag `v13.0` (the release for CUDA 13.0; the toolchain is CUDA 13.0.3). It is a lightweight
  tag on commit `3f1c50965017932fc81e6d94a3fc9e04c105b312` (2025-08-05).
- Licence: BSD-3-Clause (`LICENSE` in the checkout).
- Pins: `ICUDA_CUDA_SAMPLES_TAG` and `ICUDA_CUDA_SAMPLES_COMMIT` in `toolchain/pins.env`.
- `toolchain/fetch-cuda-samples.sh` clones into `third_party/cuda-samples` (gitignored) and checks out the pinned
  commit. On an existing checkout it refuses one that is dirty or at another commit, and exits 0 when the checkout is
  already pinned and clean.

## Method

1. **Triage.** `toolchain/cuda-samples.triage` has one tab-separated row per sample, with these columns:
   - the sample path
   - the bucket
   - needs (feature tags)
   - for bucket A, the sources exactly as the sample's `add_executable` lists them
   - for bucket B, the reason; for A, an optional note

   The rows come from reading each sample's sources and CMakeLists. Hits found only by regex were confirmed in the
   source. For example, the TensorCoreGemm samples and `NV12toBGRandResize` include `cuda.h` for its types only and
   make no driver calls. `deviceQuery`'s driver API wrapper (`cuDeviceGetAttribute`) is compiled only for
   `CUDART_VERSION < 5000`, and its object has no `cu*` driver symbol, so it is A.
   `conjugateGradientMultiBlockCG` links cuBLAS and cuSPARSE in CMake but calls neither, so it is A.

   **Bucket rule, applied mechanically.**
   - B if the sample needs any of:
     - a library outside the CUDA runtime and cuBLAS (cuFFT, cuRAND's host API, cuSPARSE, cuSOLVER, NPP, nvJPEG,
       NVRTC, nvJitLink, libNVVM, cuDLA, NvSci, FreeImage, OpenMP or MPI)
     - real `cu*` driver API calls
     - a window or graphics API
     - another OS or Tegra
     - two or more GPUs (upstream `min_gpus` 2, or the sample waives with one)
     - several processes sharing memory through IPC
   - Everything else is A, including samples that use runtime features the shim lacks or stubs: textures, managed
     memory, memory pools, cooperative launch, graphs and dynamic parallelism. Their failures are results.
   - Four borderline cases stay in A:
     - `MC_EstimatePiInlineP` and `MC_SingleAsianOptionP` use only cuRAND's header-only device API.
     - `StreamPriorities` and `topologyQuery` are runtime-only, although upstream CMake builds them only on Linux
       x86_64 or skips aarch64 hosts.
   - `systemWideAtomics` is B: upstream builds it only on Linux, because it needs pageable memory access (HMM).
2. **Build.** `toolchain/build-cuda-samples.sh` checks the following, then builds every bucket-A sample. One failure
   does not stop the others.
   - The checkout is at the pinned commit and clean.
   - The triage lists exactly the checkout's samples.

   For each sample:
   - Each `.cu` goes through `toolchain/tinycc`: device code with nvcc for `sm_86` in the pinned container, host code
     with Homebrew clang at `-O2 -DNDEBUG`, `-std=c++17`. Each sample gets its own fatbin and object directories.
   - Each `.cpp` or `.c` is compiled with clang (`-O2 -DNDEBUG`, C++17 or C11).
   - The include path is `Common/`, the sample's directory, its `inc/` if there is one, and, for `.cpp`, the CUDA
     headers.
   - Everything is linked against `libicudart.a`, `libicublas.a`, `libicuda.a` and `libLLVMDemangle.a` as
     `examples/hello-cuda/build.sh` does, and a link that pulls in a non-system dylib is refused.
   - Before linking, the undefined `cuda*`/`cublas*`/`cu*` symbols of the objects are compared with what the archives
     define (`llvm-nm`), so a link error lists every missing entry point, not only the linker's first lines.
   - A compile error is marked `(device)` when nvcc produced no fatbin, and `(host)` otherwise.

   Differences from upstream's CMake build:
   - no `-rdc`: upstream sets `CUDA_SEPARABLE_COMPILATION ON` on almost every sample
   - a single architecture, sm_86
   - nvcc also gets `--extended-lambda --expt-relaxed-constexpr` (`toolchain/tinycc`)
   - `-O2 -DNDEBUG` for host code. Upstream's README builds with plain `cmake ..`, which sets no build type, so there
     `NDEBUG` is not defined and there is no `-O3`; only a Release build has both. With `-DNDEBUG` the host-side
     `assert()` calls are compiled out in `simpleAssert` and in 7 other built samples (`mergeSort`, `eigenvalues`,
     `histogram`, `scan`, `sortingNetworks`, `dwtHaar1D`, `dxtc`): a failed precondition there would not stop the run.
     nvcc does not get `-DNDEBUG`.
   - the host `min`/`max` of `toolchain/cuda-samples-host-compat.h` are plain comparisons, not CUDA's `fmin`/`fmax`
     forms, so they differ for NaN inputs.

   Differences from upstream in what the runtime answers (the shim, not NVIDIA's libcudart):
   - `cudaEventElapsedTime` is not GPU time. The driver takes no timestamp on the GPU when an event completes (an
     event is a point on the driver's timeline; `tinynv_event_elapsed` refuses, `libicuda/src/drv/tinynv.c`). So
     `cudaEventRecord` of an event made without `cudaEventDisableTiming` waits until the event has completed and then
     reads the host's monotonic clock (`CLOCK_MONOTONIC`). `cudaEventElapsedTime(ms, start, end)` is end's reading
     minus start's, in milliseconds. That differs from NVIDIA's in four ways:
     - Each reading lags the GPU's completion by the host's polling and wake-up latency, and the two lags need not be
       equal. The interval also includes the host time to submit the work between the two records, because the GPU
       is idle from start's completion until that work arrives. For short intervals these dominate.
     - Each timed record is a synchronisation point: work recorded around it on other streams does not overlap
       with it, so samples that time overlapping streams (`simpleMultiCopy`, `simpleHyperQ`, `simpleStreams`)
       measure serialised work. Events made with `cudaEventDisableTiming` (all of ggml-cuda's) do not wait.
     - `cudaErrorNotReady` is never returned: a timed event is complete once its record returns.
     - Resolution is the host clock's (nanoseconds), not NVIDIA's 0.5 microseconds.

     Two error cases are the ones the CUDA 13.0 header states: an event made with `cudaEventDisableTiming`, or never
     recorded, gives `cudaErrorInvalidResourceHandle`. Two are the shim's own choice, since the header says nothing
     about captures: an event recorded only into a stream capture gives `cudaErrorCapturedEvent` while that capture
     runs (as `cudaEventSynchronize` does here), and `cudaErrorInvalidResourceHandle` once it has ended, because a
     captured record is not an eager one.

     The wait inside a timed `cudaEventRecord` is libicuda's `tinynv_event_sync`, the same as
     `cudaEventSynchronize`. It takes the driver's library lock (`WITH_LOCK`, `libicuda/src/drv/tinynv.c`). While it
     waits for the compute timeline it gives the lock up and yields after the first 50 microseconds of each poll
     (`tinynv_exec_wait`, `libicuda/src/exec/timeline.c`), so other threads' driver calls run in between. While it
     waits for the copy channel (`exi_ce_wait`) it keeps the lock, so other threads' driver calls wait. Each of the
     two waits gives up after 30 s: the record then fails with `cudaErrorLaunchFailure`, which is sticky, as a failed
     `cudaEventSynchronize` is.
   - `cudaDriverGetVersion` reports `CUDART_VERSION` of the headers the shim was built against (13000), the same
     number as `cudaRuntimeGetVersion`. There is no NVIDIA driver: libicuda is linked into the same binary as the
     runtime, so the CUDA version the "driver" serves is the runtime's. It is not a capability claim beyond what the
     shim implements: `graphMemoryNodes`, `graphMemoryFootprint` and `graphConditionalNodes` compare it with 11040 or
     12030 to decide whether to run, and pass that gate here although the shim has none of their graph entry points.
3. **Null-device run.** The script runs each built sample once in a fresh copy of its sample directory, never inside
   the checkout, under `env -i PATH=/usr/bin:/bin ICUDA_NULL_DEVICE=1`. So `TINYNV_SOCKET` is unset and nothing
   reaches a GPU or icudad. stdin is `/dev/null` and there is a 60 s alarm. It records:
   - the exit status
   - the number of `tinynv: would launch` lines
   - the first shim or driver warning

   Kernels do not execute on the null device, so a failed self-check is expected there. Two more limits:
   - The null device reports a compute 12.0 profile (`shim/cudart/cudart.c:131`), so capability checks do not behave as
     they would on the card.
   - The driver loader leaves the device-code symbols `vprintf` and `__assertfail` unresolved
     (`libicuda/src/bringup/image.c`, the `out->unresolved++` branch). A kernel that calls device `printf` or a failing
     `assert` would jump to an unpatched address on the card.

   After the runs, the script checks that the checkout is still clean.
4. **Device printf/assert.** A check made by hand for this table, not by the script. For each built sample, every ELF
   image in the fatbins nvcc left in `work/<sample>/fat/` is read: the undefined symbols of its symbol table, and the
   relocations against them. The images are stored uncompressed (the shim reads them as plain ELF). The column says
   "none" when no image has `vprintf` or `__assertfail`, and otherwise names the symbol and says from the source
   whether the call is on the normal path. A second method, `strings -a` over the same fatbins, finds the same three
   samples. In all three the symbol has one relocation, and no built sample has any other undefined device symbol.

### Accommodation (the only one)

`toolchain/cuda-samples-host-compat.h` is force-included into the host half of every `.cu`, through tinycc's
`ICUDA_COMPAT_H`, in place of the default `shim/include/icudart_compat.h`, which it includes. It adds two things that
nvcc's toolchain gives host code and clang's CUDA host mode does not:

- the host `min`/`max` overloads that CUDA's `crt/math_functions.hpp` declares under nvcc (int, unsigned, long,
  long long, float, double, and the mixed pairs)
- `<new>`, which nvcc's `crt/common_functions.h` includes for host code

This follows the llm.c precedent (`toolchain/llmc-host-compat.h`). Without it, 10 more samples stop at a compile error
("no matching function for call to 'max'/'min'", or placement new without `<new>`):

- `simpleMultiCopy`, `simpleStreams`, `reductionMultiBlockCG`, `shfl_scan` and `threadFenceReduction`
- `newdelete`, `lineOfSight`, `dxtc`, `alignedTypes` and `transpose`

With it, all 10 reach the link step. `reductionMultiBlockCG`, `dxtc` and `alignedTypes` now build; the other 7 fail on
missing shim symbols. No sample source was changed. The shim APIs added for the samples are `cudaGetErrorName`, then
`cudaEventCreate`, `cudaEventElapsedTime`, `cudaStreamCreate`, `cudaDriverGetVersion`, `cudaMemcpyToSymbol` and
`cudaMemcpyFromSymbol`.

### Not counted as samples

These directories have no `add_executable`:

- `Samples/7_libNVVM/common` and `utils`: support files.
- `Samples/7_libNVVM/cuda-shared-memory` and `syscalls`: `.ll` inputs that upstream's CTest feeds to `ptxgen`.
- `Samples/8_Platform_Specific/Tegra`: the parent directory of the Tegra samples.

## Reproduce

```
toolchain/fetch-cuda-samples.sh
nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 CUDA_INC=<cuda-13>/include SHIM_CUBIN_DIR=<shim-cubins> \
  build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a
DOCKER_CONTEXT=orbstack ICUDA_CUDA_HOME=<cuda-13> ICUDA_LLVM_PREFIX=/opt/homebrew/opt/llvm \
  bash toolchain/build-cuda-samples.sh            # [--no-run] [NAME...] builds only the named samples
```

Every run, including one limited to named samples, first deletes the whole output directory
(`$ICUDA_OUT/sm_86/cuda-samples`). For the card run, use the binaries of a full run.

Environment overrides:

- `ICUDA_LIB_DIR`: the archives (default `build/sm86`)
- `ICUDA_CUDA_HOME`: the CUDA headers (default `$ICUDA_OUT/cuda-13`)
- `ICUDA_OUT`: the output root (default `build/cuda`)
- `ICUDA_LLVM_PREFIX` and `ICUDA_SYSROOT`

Outputs go under `$ICUDA_OUT/sm_86/cuda-samples/`:

- `bin/`: the binaries
- `results.tsv`: one row per sample
- `logs/<sample>/`: compile, link and null-run logs
- `run/<sample>/`: the run copies
- `build-info.txt`

The table below is `results.tsv` joined with the triage. The final run's summary printed exactly the counts in
"Result".

## Card run

Done for `vectorAdd` only: 2026-11-28, build c99e5e49b083 (before `cudaGetErrorName`), rc 0 and `Test PASSED`; log
`~/icuda-card-logs/icuda-samples/20261128-140810`, run V1. `simpleCooperativeGroups` was deliberately not run on the
card, because its kernel always calls device `printf` and the loader leaves `vprintf` unpatched. The same holds for
`simplePrintf`.

For each built sample:

1. Run `bin/<name>` with no arguments (upstream's `test_args.json` lists none of the 54) and with its working
   directory in `run/<name>/`.
2. Give it the environment the card-run harness gives the hello-cuda binaries: an empty environment plus
   `TINYNV_SOCKET` (icudad's socket) and `TINYNV_FW_DIR` (see `examples/hello-cuda/README.md`).

Upstream's pass criterion (`run_tests.py`) is exit code 0. Each row's "pass criterion" column adds what the sample
prints. Check that the binary's build id (`strings -a bin/<name> | grep '^icuda '`) matches the commit being tested.

## All samples

"needs" uses the triage tags. Graphics and window tags:

- `opengl` and `glut`: an OpenGL/GLUT window
- `gles`: OpenGL ES
- `glfw`: a GLFW window
- `egl` and `x11`

Runtime features:

- `managed`: managed (unified) memory
- `mempool`: `cudaMallocAsync` and memory pools
- `coop-launch`: a cooperative grid launch
- `cdp`: dynamic parallelism
- `symbols`: `cudaMemcpyToSymbol` and related calls
- `event-timing`: `cudaEventElapsedTime`
- `mapped-host`: zero-copy host memory
- `host-register`: `cudaHostRegister`
- `curand-device`: cuRAND's header-only device API

| sample | category | bucket | needs | offline build | first error | null device | device printf/assert | pass criterion on hardware | card command | card result |
|---|---|---|---|---|---|---|---|---|---|---|
| asyncAPI | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaEventQuery`, `cudaProfilerStart`, `cudaProfilerStop` | not run | - | - | - | not run |
| clock | 0_Introduction | A | runtime | built | - | exit 0 (0 launches) | none | no host-side check: exit 0 and `Average clocks/block = ...`. Its kernel does not resolve: the device symbol is `_Z14timedReductionPKfPfPl` (`clock_t` is `long` in device code), the host registers `_ZL14timedReductionPKfPfPm` (`unsigned long` on macOS), so the launch fails, and the sample, which checks no launch error, still exits 0 | `bin/clock` | rc 0 but the launch failed (`has no device code in this process`); `Average clocks/block = 0.000000` |
| clock_nvrtc | 0_Introduction | B: NVRTC and the driver API (cuModuleLoadData, cuLaunchKernel) | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| cudaOpenMP | 0_Introduction | B: OpenMP host runtime (not part of the toolchain) | runtime, openmp | out of scope | - | not run | - | - | - | not run |
| fp16ScalarProduct | 0_Introduction | A | runtime, fp16 | built | - | exit 0 (2 launches) | none | exit 0 and `&&&& fp16ScalarProduct PASSED` (the native and intrinsic results agree; on the null device both are 0, so PASSED there means nothing) | `bin/fp16ScalarProduct` | passed its own check, rc 0 |
| matrixMul | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaProfilerStart`, `cudaProfilerStop` | not run | - | - | - | not run |
| matrixMul_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| matrixMulDrv | 0_Introduction | B: driver API (cuInit, cuModuleLoad, cuLaunchKernel) | driver-api | out of scope | - | not run | - | - | - | not run |
| matrixMulDynlinkJIT | 0_Introduction | B: driver API loaded at run time from libcuda (dlopen), PTX JIT | driver-api | out of scope | - | not run | - | - | - | not run |
| mergeSort | 0_Introduction | A | runtime | built | - | exit 1 (49 launches) | none | exit 0 (keys and values checked on the host; `***corrupted!!!***` on a failure) | `bin/mergeSort` | passed its own check, rc 0 |
| simpleAssert | 0_Introduction | A | runtime, device-assert | built | - | exit 0 (0 launches) | referenced (`__assertfail`): normal path in the kernel (`assert(gtid < N)` fails for threads 60..63), but on macOS the host exits before the launch | none on macOS: it prints `simpleAssert is not current supported on Mac OSX` and exits 0 before any CUDA call, so it tests nothing here | `bin/simpleAssert` | not run: deliberately (`__assertfail`; on macOS it exits before any CUDA call) |
| simpleAssert_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| simpleAtomicIntrinsics | 0_Introduction | A | runtime, atomics | built | - | exit 1 (1 launch) | none | exit 0 and `simpleAtomicIntrinsics completed, returned OK` | `bin/simpleAtomicIntrinsics` | passed its own check, rc 0 |
| simpleAtomicIntrinsics_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| simpleAttributes | 0_Introduction | A | runtime, stream-attrs | link error | missing: `cudaCtxResetPersistingL2Cache`, `cudaDeviceSetLimit`, `cudaStreamSetAttribute` | not run | - | - | - | not run |
| simpleAWBarrier | 0_Introduction | A | runtime, coop-launch, occupancy, async-copy | built | - | exit 2 (0 launches) | none | waives: the shim reports `cudaDevAttrCooperativeLaunch` 0, so it prints `does not support Cooperative Kernel Launch, Waiving the run` and exits 2 (EXIT_WAIVED), on the card too | `bin/simpleAWBarrier` | waived by the sample, rc 2 (no cooperative launch) |
| simpleCallback | 0_Introduction | A | runtime, host-callback, host-threads | link error | missing: `cudaStreamAddCallback` | not run | - | - | - | not run |
| simpleCooperativeGroups | 0_Introduction | A | runtime | built | - | exit 0 (1 launch) | referenced (`vprintf`): normal path, the kernel always prints its sums | exit 0 and `...Done.`; no host-side check: the sums are printed by the kernel (device printf) as `Sum of all ranks 0..63 in threadBlockGroup is 2016 (expected 2016)` and four `... tiledPartition16 group is ...` lines | `bin/simpleCooperativeGroups` | not run: deliberately, its kernel always calls device printf |
| simpleCubemapTexture | 0_Introduction | A | runtime, texture, 3d-memcpy | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMalloc3DArray`, `cudaMemcpy3D` | not run | - | - | - | not run |
| simpleCUDA2GL | 0_Introduction | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleDrvRuntime | 0_Introduction | B: driver API (cuModuleLoadData, cuLaunchKernel) | driver-api, runtime | out of scope | - | not run | - | - | - | not run |
| simpleHyperQ | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (0 launches) | none | not yet stated | `bin/simpleHyperQ` | not yet run |
| simpleIPC | 0_Introduction | B: cudaIpc* between forked processes (Linux/Windows only) | ipc, multi-process | out of scope | - | not run | - | - | - | not run |
| simpleLayeredTexture | 0_Introduction | A | runtime, texture, 3d-memcpy | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMalloc3DArray`, `cudaMemcpy3D` | not run | - | - | - | not run |
| simpleMPI | 0_Introduction | B: MPI | mpi | out of scope | - | not run | - | - | - | not run |
| simpleMultiCopy | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (22 launches) | none | not yet stated | `bin/simpleMultiCopy` | not yet run |
| simpleMultiGPU | 0_Introduction | A | runtime | built | - | exit 1 (1 launch) | none | not yet stated | `bin/simpleMultiGPU` | not yet run |
| simpleOccupancy | 0_Introduction | A | runtime, occupancy, event-timing | built | - | exit 255 (1 launch) | none | not yet stated | `bin/simpleOccupancy` | not yet run |
| simpleP2P | 0_Introduction | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p | out of scope | - | not run | - | - | - | not run |
| simplePitchLinearTexture | 0_Introduction | A | runtime, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMallocPitch`, `cudaMemcpy2D`, `cudaMemcpyToArray`, `cudaMemset2D` | not run | - | - | - | not run |
| simplePrintf | 0_Introduction | A | runtime, device-printf | built | - | exit 0 (1 launch) | referenced (`vprintf`): normal path, every thread of the kernel prints | no host-side check: exit 0; the kernel's device printf lines (`[b, t]:\t\tValue is:10`) are the test | `bin/simplePrintf` | not run: deliberately, its kernel always calls device printf |
| simpleStreams | 0_Introduction | A | runtime, host-register, event-timing | built | - | exit 1 (501 launches) | none | not yet stated | `bin/simpleStreams` | not yet run |
| simpleSurfaceWrite | 0_Introduction | A | runtime, texture, surface | link error | missing: `cudaCreateChannelDesc`, `cudaCreateSurfaceObject`, `cudaCreateTextureObject`, `cudaDestroySurfaceObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMallocArray` | not run | - | - | - | not run |
| simpleTemplates | 0_Introduction | A | runtime | built | - | exit 1 (2 launches) | none | exit 0 and `Test Results: 0 Failures` | `bin/simpleTemplates` | passed its own check, rc 0 |
| simpleTexture | 0_Introduction | A | runtime, texture | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMemcpyToArray` | not run | - | - | - | not run |
| simpleTexture3D | 0_Introduction | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleTextureDrv | 0_Introduction | B: driver API | driver-api | out of scope | - | not run | - | - | - | not run |
| simpleVoteIntrinsics | 0_Introduction | A | runtime | built | - | exit 1 (3 launches) | none | exit 0 and three `OK` lines (`ERROR` on a mismatch) | `bin/simpleVoteIntrinsics` | passed its own check, rc 0 |
| simpleZeroCopy | 0_Introduction | A | runtime, mapped-host, host-register | built | - | exit 0 (0 launches) | none | waives: the shim reports `cudaDevAttrCanMapHostMemory` 0, so it prints `does not support mapping CPU host memory!` and exits 0 before any launch, on the card too | `bin/simpleZeroCopy` | rc 0 but nothing was launched (it stops after `Using CUDA Host Allocated`) |
| systemWideAtomics | 0_Introduction | B: upstream builds it on Linux x86_64 only (pageable memory access, HMM) | managed, linux-only | out of scope | - | not run | - | - | - | not run |
| template | 0_Introduction | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 (compared with a host reference; no pass line) | `bin/template` | ran, rc 0; the sample does not check its result without its regression option |
| UnifiedMemoryStreams | 0_Introduction | B: OpenMP host runtime (not part of the toolchain) | openmp, cublas, managed | out of scope | - | not run | - | - | - | not run |
| vectorAdd | 0_Introduction | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 and `Test PASSED` (it compares every element on the host and exits 1 on the first mismatch) | `bin/vectorAdd` | passed its own check, rc 0 (`Test PASSED`; also on 2026-11-28 with the earlier build c99e5e49b083, run V1 of `20261128-140810`) |
| vectorAdd_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| vectorAddDrv | 0_Introduction | B: driver API | driver-api | out of scope | - | not run | - | - | - | not run |
| vectorAddMMAP | 0_Introduction | B: driver API virtual memory management (cuMemCreate, cuMemMap) | driver-api | out of scope | - | not run | - | - | - | not run |
| deviceQuery | 1_Utilities | A | runtime, p2p | built | - | exit 0 (0 launches) | no device code | not yet stated | `bin/deviceQuery` | not yet run |
| deviceQueryDrv | 1_Utilities | B: driver API | driver-api | out of scope | - | not run | - | - | - | not run |
| topologyQuery | 1_Utilities | A | runtime, p2p | link error | missing: `cudaDeviceGetP2PAttribute` | not run | - | - | - | not run |
| boxFilter | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| convolutionSeparable | 2_Concepts_and_Techniques | A | runtime, symbols | built | - | exit 1 (34 launches) | none | not yet stated | `bin/convolutionSeparable` | not yet run |
| convolutionTexture | 2_Concepts_and_Techniques | A | runtime, texture, symbols | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMemcpyToArray` | not run | - | - | - | not run |
| dct8x8 | 2_Concepts_and_Techniques | A | runtime, texture, pitched | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMallocPitch`, `cudaMemcpy2D`, `cudaMemcpy2DToArray` | not run | - | - | - | not run |
| EGLStream_CUDA_CrossGPU | 2_Concepts_and_Techniques | B: EGL streams, driver API, two GPUs | egl, driver-api, multi-gpu | out of scope | - | not run | - | - | - | not run |
| EGLStream_CUDA_Interop | 2_Concepts_and_Techniques | B: EGL streams and the driver API | egl, driver-api | out of scope | - | not run | - | - | - | not run |
| eigenvalues | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 and `Test Succeeded!` | `bin/eigenvalues` | passed its own check, rc 0 |
| FunctionPointers | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| histogram | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (68 launches) | none | exit 0 and `Test passed` | `bin/histogram` | passed its own check, rc 0 |
| imageDenoising | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| inlinePTX | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 and `Test Successful.` | `bin/inlinePTX` | passed its own check, rc 0 |
| inlinePTX_nvrtc | 2_Concepts_and_Techniques | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| interval | 2_Concepts_and_Techniques | A | runtime, event-timing, func-attrs | link error | missing: `cudaDeviceSetLimit`, `cudaFuncSetCacheConfig` | not run | - | - | - | not run |
| MC_EstimatePiInlineP | 2_Concepts_and_Techniques | A | runtime, curand-device | built | - | exit 0 (2 launches) | none | no `computed result ... does not match expected result` line; it exits 0 on a mismatch too | `bin/MC_EstimatePiInlineP` | passed its own check, rc 0 (no PASSED line; pi 3.140440, relative error 3.7e-4) |
| MC_EstimatePiInlineQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandGetDirectionVectors32) | curand | out of scope | - | not run | - | - | - | not run |
| MC_EstimatePiP | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | - | not run |
| MC_EstimatePiQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | - | not run |
| MC_SingleAsianOptionP | 2_Concepts_and_Techniques | A | runtime, curand-device | built | - | exit 0 (3 launches) | none | no `computed result ... does not match expected result` line; it exits 0 on a mismatch too | `bin/MC_SingleAsianOptionP` | passed its own check, rc 0 (no PASSED line; value 5.17636 against the expected 5.16253) |
| particles | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| radixSortThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | built | - | exit 0 (600 launches) | none | not yet stated | `bin/radixSortThrust` | not yet run |
| reduction | 2_Concepts_and_Techniques | A | runtime | built | - | exit 0 (201 launches) | none | `Test passed`; it exits 0 on a failure too | `bin/reduction` | passed its own check, rc 0 |
| reductionMultiBlockCG | 2_Concepts_and_Techniques | A | runtime, coop-launch, occupancy | built | - | exit 2 (0 launches) | none | waives, as simpleAWBarrier: `Waiving the run`, exit 2, on the card too | `bin/reductionMultiBlockCG` | waived by the sample, rc 2 (no cooperative launch) |
| scalarProd | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 and `Test passed` | `bin/scalarProd` | passed its own check, rc 0 |
| scan | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (3300 launches) | none | exit 0 and every `...Results Match` (`DON'T Match` on a failure) | `bin/scan` | passed its own check, rc 0 |
| segmentationTreeThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | built | - | exit 1 (38 launches) | none | not yet stated | `bin/segmentationTreeThrust` | not yet run |
| shfl_scan | 2_Concepts_and_Techniques | A | runtime, event-timing | built | - | exit 1 (5 launches) | none | not yet stated | `bin/shfl_scan` | not yet run |
| sortingNetworks | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (290 launches) | none | exit 0 and `OK` lines (`***corrupted!!!***` on a failure) | `bin/sortingNetworks` | passed its own check, rc 0 |
| streamOrderedAllocation | 2_Concepts_and_Techniques | A | runtime, mempool, event-timing | link error | missing: `cudaDeviceGetDefaultMemPool`, `cudaFreeAsync`, `cudaMallocAsync`, `cudaMemPoolSetAttribute` | not run | - | - | - | not run |
| streamOrderedAllocationIPC | 2_Concepts_and_Techniques | B: memory-pool IPC between forked processes (Linux only), driver API | ipc, multi-process, driver-api, mempool | out of scope | - | not run | - | - | - | not run |
| streamOrderedAllocationP2P | 2_Concepts_and_Techniques | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p, mempool | out of scope | - | not run | - | - | - | not run |
| threadFenceReduction | 2_Concepts_and_Techniques | A | runtime, symbols | built | - | exit 1 (101 launches) | none | not yet stated | `bin/threadFenceReduction` | not yet run |
| threadMigration | 2_Concepts_and_Techniques | B: driver API (contexts moved between threads) | driver-api | out of scope | - | not run | - | - | - | not run |
| bf16TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | not yet stated | `bin/bf16TensorCoreGemm` | not yet run |
| binaryPartitionCG | 3_CUDA_Features | A | runtime, occupancy | built | - | exit 0 (1 launch) | none | no host-side check: exit 0 and `...Done.`; the printed counts and sums are not compared with anything | `bin/binaryPartitionCG` | ran, rc 0; the sample does not check its result |
| bindlessTexture | 3_CUDA_Features | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| cdpAdvancedQuicksort | 3_CUDA_Features | A | runtime, cdp, thrust, event-timing | compile error | cdpAdvancedQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(263): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(275): error: k | not run | - | - | - | not run |
| cdpBezierTessellation | 3_CUDA_Features | A | runtime, cdp | compile error | BezierLineCDP.cu (device): /ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLineCDP.cu(105): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLine | not run | - | - | - | not run |
| cdpQuadtree | 3_CUDA_Features | A | runtime, cdp, thrust | compile error | cdpQuadtree.cu (device): /ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu(540): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu". | not run | - | - | - | not run |
| cdpSimplePrint | 3_CUDA_Features | A | runtime, cdp, device-printf | compile error | cdpSimplePrint.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu(91): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu". | not run | - | - | - | not run |
| cdpSimpleQuicksort | 3_CUDA_Features | A | runtime, cdp | compile error | cdpSimpleQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(115): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(123): error: kernel laun | not run | - | - | - | not run |
| cudaCompressibleMemory | 3_CUDA_Features | B: driver API (cuMemCreate with compression) | driver-api | out of scope | - | not run | - | - | - | not run |
| cudaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | not yet stated | `bin/cudaTensorCoreGemm` | not yet run |
| dmmaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | not yet stated | `bin/dmmaTensorCoreGemm` | not yet run |
| globalToShmemAsyncCopy | 3_CUDA_Features | A | runtime, async-copy, event-timing | compile error | globalToShmemAsyncCopy.cu (host): Samples/3_CUDA_Features/globalToShmemAsyncCopy/globalToShmemAsyncCopy.cu:543:89: error: initialization is not supported for __shared__ variables 1 error generated when compiling for host. | not run | - | - | - | not run |
| graphConditionalNodes | 3_CUDA_Features | A | runtime, graphs, graph-conditional | link error | missing: `cudaGraphAddNode`, `cudaGraphConditionalHandleCreate`, `cudaGraphCreate`, `cudaStreamBeginCaptureToGraph`, `cudaStreamGetCaptureInfo`, `cudaStreamUpdateCaptureDependencies` | not run | - | - | - | not run |
| graphMemoryFootprint | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaDeviceGetGraphMemAttribute`, `cudaDeviceGraphMemTrim`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphCreate` | not run | - | - | - | not run |
| graphMemoryNodes | 3_CUDA_Features | A | runtime, graphs, mempool, managed | link error | missing: `cudaFreeAsync`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphAddMemcpyNode1D`, `cudaGraphCreate`, `cudaMallocAsync` | not run | - | - | - | not run |
| immaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | not yet stated | `bin/immaTensorCoreGemm` | not yet run |
| jacobiCudaGraphs | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphCreate`, `cudaGraphExecKernelNodeSetParams` | not run | - | - | - | not run |
| memMapIPCDrv | 3_CUDA_Features | B: driver API memory-map IPC between processes | driver-api, ipc, multi-process | out of scope | - | not run | - | - | - | not run |
| newdelete | 3_CUDA_Features | A | runtime, device-heap | link error | missing: `cudaDeviceSetLimit` | not run | - | - | - | not run |
| ptxjit | 3_CUDA_Features | B: driver API (cuLinkCreate, PTX JIT) | driver-api | out of scope | - | not run | - | - | - | not run |
| simpleCudaGraphs | 3_CUDA_Features | A | runtime, graphs, host-callback | link error | missing: `cudaGraphAddHostNode`, `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphClone`, `cudaGraphCreate`, `cudaLaunchHostFunc` | not run | - | - | - | not run |
| StreamPriorities | 3_CUDA_Features | A | runtime, stream-priority, event-timing | link error | missing: `cudaDeviceGetStreamPriorityRange`, `cudaStreamCreateWithPriority` | not run | - | - | - | not run |
| tf32TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | not yet stated | `bin/tf32TensorCoreGemm` | not yet run |
| warpAggregatedAtomicsCG | 3_CUDA_Features | A | runtime | built | - | exit 0 (3 launches) | none | `Warp Aggregated Atomics PASSED`; it exits 0 after `FAILED` too | `bin/warpAggregatedAtomicsCG` | passed its own check, rc 0 |
| batchCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgemmBatched`, `cublasDgemm_v2`, `cublasSetMatrix` | not run | - | - | - | not run |
| boxFilterNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| cannyEdgeDetectorNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| conjugateGradient | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas | out of scope | - | not run | - | - | - | not run |
| conjugateGradientCudaGraphs | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas, graphs | out of scope | - | not run | - | - | - | not run |
| conjugateGradientMultiBlockCG | 4_CUDA_Libraries | A | runtime, coop-launch, managed, occupancy, event-timing | built | - | exit 2 (0 launches) | none | not yet stated | `bin/conjugateGradientMultiBlockCG` | not yet run |
| conjugateGradientMultiDeviceCG | 4_CUDA_Libraries | B: two GPUs (upstream min_gpus 2) | multi-gpu, managed, coop-launch | out of scope | - | not run | - | - | - | not run |
| conjugateGradientPrecond | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas | out of scope | - | not run | - | - | - | not run |
| conjugateGradientUM | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas, managed | out of scope | - | not run | - | - | - | not run |
| cudaNvSci | 4_CUDA_Libraries | B: NvSciBuf/NvSciSync | nvsci, driver-api | out of scope | - | not run | - | - | - | not run |
| cuSolverDn_LinearSolver | 4_CUDA_Libraries | B: cuSOLVER | cusolver, cublas | out of scope | - | not run | - | - | - | not run |
| cuSolverRf | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | - | not run |
| cuSolverSp_LinearSolver | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | - | not run |
| cuSolverSp_LowlevelCholesky | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | - | not run |
| cuSolverSp_LowlevelQR | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | - | not run |
| FilterBorderControlNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| freeImageInteropNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| histEqualizationNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| jitLto | 4_CUDA_Libraries | B: nvJitLink, NVRTC and the driver API | nvjitlink, nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| lineOfSight | 4_CUDA_Libraries | A | runtime, texture, thrust, pitched | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMemcpy2DToArray` | not run | - | - | - | not run |
| matrixMulCUBLAS | 4_CUDA_Libraries | A | runtime, cublas, event-timing | built | - | exit 1 (31 launches) | no device code | not yet stated | `bin/matrixMulCUBLAS` | not yet run |
| MersenneTwisterGP11213 | 4_CUDA_Libraries | B: cuRAND host library | curand | out of scope | - | not run | - | - | - | not run |
| nvJPEG | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | - | not run |
| nvJPEG_encoder | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | - | not run |
| oceanFFT | 4_CUDA_Libraries | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | - | not run |
| randomFog | 4_CUDA_Libraries | B: cuRAND and OpenGL/GLUT | curand, opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasGetVector`, `cublasSetVector` | not run | - | - | - | not run |
| simpleCUBLAS_LU | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgetrfBatched` | not run | - | - | - | not run |
| simpleCUBLASXT | 4_CUDA_Libraries | A | runtime, cublas, cublasXt | link error | missing: `cublasXtCreate`, `cublasXtDestroy`, `cublasXtDeviceSelect`, `cublasXtSetBlockDim`, `cublasXtSgemm` | not run | - | - | - | not run |
| simpleCUFFT | 4_CUDA_Libraries | B: cuFFT | cufft | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_2d_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_callback | 4_CUDA_Libraries | B: cuFFT (static, with device callbacks) | cufft | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | - | not run |
| watershedSegmentationNPP | 4_CUDA_Libraries | B: NPP | npp | out of scope | - | not run | - | - | - | not run |
| bicubicTexture | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| bilateralFilter | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| binomialOptions | 5_Domain_Specific | A | runtime, symbols | built | - | exit 1 (1 launch) | none | not yet stated | `bin/binomialOptions` | not yet run |
| binomialOptions_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| BlackScholes | 5_Domain_Specific | A | runtime | built | - | exit 1 (512 launches) | none | exit 0 and `Test passed` | `bin/BlackScholes` | passed its own check, rc 0 |
| BlackScholes_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| convolutionFFT2D | 5_Domain_Specific | B: cuFFT | cufft | out of scope | - | not run | - | - | - | not run |
| dwtHaar1D | 5_Domain_Specific | A | runtime | built | - | exit 0 (3 launches) | none | `Test success!`; it exits 0 after `Test failure!` too | `bin/dwtHaar1D` | passed its own check, rc 0 |
| dxtc | 5_Domain_Specific | A | runtime | built | - | exit 1 (2 launches) | none | exit 0 and `Test passed`. The sample never copies to its `__constant__ kColorMetric` from the host; the null-device log of 75906e72ec78 has no `__cudaRegisterVar` line (the variable is registered, not stubbed) | `bin/dxtc` | passed its own check, rc 0 (`RMS(reference, result) = 0.000000`), with build c454a3bca902, which logged `kColorMetric` as a stub |
| fastWalshTransform | 5_Domain_Specific | A | runtime | built | - | exit 0 (22 launches) | none | `Test passed`; it exits 0 after `Test failed!` too | `bin/fastWalshTransform` | passed its own check, rc 0 |
| FDTD3d | 5_Domain_Specific | A | runtime, symbols, event-timing | built | - | exit 1 (5 launches) | none | not yet stated | `bin/FDTD3d` | not yet run |
| fluidsGL | 5_Domain_Specific | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | - | not run |
| HSOpticalFlow | 5_Domain_Specific | A | runtime, texture | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject` | not run | - | - | - | not run |
| Mandelbrot | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| marchingCubes | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| MonteCarloMultiGPU | 5_Domain_Specific | B: cuRAND host library (curandCreateGeneratorHost) | curand | out of scope | - | not run | - | - | - | not run |
| nbody | 5_Domain_Specific | B: OpenGL/GLUT window (also with -benchmark), OpenMP | opengl, glut, openmp | out of scope | - | not run | - | - | - | not run |
| NV12toBGRandResize | 5_Domain_Specific | A | runtime, managed, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaMemcpy2D` | not run | - | - | - | not run |
| p2pBandwidthLatencyTest | 5_Domain_Specific | A | runtime, p2p, event-timing | link error | missing: `cudaDeviceDisablePeerAccess` | not run | - | - | - | not run |
| postProcessGL | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| quasirandomGenerator | 5_Domain_Specific | A | runtime, symbols | built | - | exit 1 (42 launches) | none | not yet stated | `bin/quasirandomGenerator` | not yet run |
| quasirandomGenerator_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| recursiveGaussian | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleD3D11 | 5_Domain_Specific | B: Direct3D 11 (Windows) | d3d11, windows-only | out of scope | - | not run | - | - | - | not run |
| simpleD3D11Texture | 5_Domain_Specific | B: Direct3D 11 (Windows) | d3d11, windows-only | out of scope | - | not run | - | - | - | not run |
| simpleD3D12 | 5_Domain_Specific | B: Direct3D 12 (Windows) | d3d12, windows-only | out of scope | - | not run | - | - | - | not run |
| simpleGL | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleVulkan | 5_Domain_Specific | B: Vulkan window | vulkan, glfw | out of scope | - | not run | - | - | - | not run |
| simpleVulkanMMAP | 5_Domain_Specific | B: Vulkan window, driver API | vulkan, glfw, driver-api, curand | out of scope | - | not run | - | - | - | not run |
| smokeParticles | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| SobelFilter | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| SobolQRNG | 5_Domain_Specific | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 (L1 error below 1e-6; no pass line) | `bin/SobolQRNG` | passed its own check, rc 0 |
| stereoDisparity | 5_Domain_Specific | A | runtime, texture, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject` | not run | - | - | - | not run |
| volumeFiltering | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| volumeRender | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| vulkanImageCUDA | 5_Domain_Specific | B: Vulkan window | vulkan, glfw, driver-api | out of scope | - | not run | - | - | - | not run |
| alignedTypes | 6_Performance | A | runtime | built | - | exit 1 (384 launches) | none | exit 0 and `Test passed` | `bin/alignedTypes` | passed its own check, rc 0 |
| cudaGraphsPerfScaling | 6_Performance | A | runtime, graphs, event-timing | link error | missing: `cudaGraphInstantiateWithFlags`, `cudaGraphUpload` | not run | - | - | - | not run |
| LargeKernelParameter | 6_Performance | A | runtime, symbols | built | - | exit 255 (1 launch) | none | not yet stated | `bin/LargeKernelParameter` | not yet run |
| transpose | 6_Performance | A | runtime, event-timing | built | - | exit 1 (808 launches) | none | not yet stated | `bin/transpose` | not yet run |
| UnifiedMemoryPerf | 6_Performance | A | runtime, managed, mapped-host | link error | missing: `cudaMemPrefetchAsync`, `cudaStreamAttachMemAsync` | not run | - | - | - | not run |
| cuda-c-linking | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api | out of scope | - | not run | - | - | - | not run |
| device-side-launch | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api, cdp | out of scope | - | not run | - | - | - | not run |
| ptxgen | 7_libNVVM | B: libNVVM | nvvm | out of scope | - | not run | - | - | - | not run |
| simple | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api | out of scope | - | not run | - | - | - | not run |
| uvmlite | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api, managed | out of scope | - | not run | - | - | - | not run |
| cudaNvSciBufMultiplanar | 8_Platform_Specific/Tegra | B: Tegra: NvSciBuf | tegra, nvsci, driver-api | out of scope | - | not run | - | - | - | not run |
| cudaNvSciNvMedia | 8_Platform_Specific/Tegra | B: Tegra: NvSci and NvMedia | tegra, nvsci, nvmedia, driver-api | out of scope | - | not run | - | - | - | not run |
| cuDLAErrorReporting | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | - | not run |
| cuDLAHybridMode | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | - | not run |
| cuDLALayerwiseStatsHybrid | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | - | not run |
| cuDLALayerwiseStatsStandalone | 8_Platform_Specific/Tegra | B: Tegra: cuDLA and NvSci | tegra, cudla, nvsci | out of scope | - | not run | - | - | - | not run |
| cuDLAStandaloneMode | 8_Platform_Specific/Tegra | B: Tegra: cuDLA and NvSci | tegra, cudla, nvsci | out of scope | - | not run | - | - | - | not run |
| EGLSync_CUDAEvent_Interop | 8_Platform_Specific/Tegra | B: Tegra: EGL sync, OpenGL ES, X11 | tegra, egl, opengl, x11, driver-api | out of scope | - | not run | - | - | - | not run |
| fluidsGLES | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES, cuFFT | tegra, cufft, gles, egl, x11 | out of scope | - | not run | - | - | - | not run |
| nbody_opengles | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES | tegra, gles, egl, x11, openmp | out of scope | - | not run | - | - | - | not run |
| simpleGLES | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES | tegra, gles, egl, x11 | out of scope | - | not run | - | - | - | not run |
| simpleGLES_EGLOutput | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES over EGLOutput | tegra, gles, egl | out of scope | - | not run | - | - | - | not run |
