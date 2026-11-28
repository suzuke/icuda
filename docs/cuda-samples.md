# NVIDIA cuda-samples on iCuda: offline build triage

How many of NVIDIA's own CUDA samples build unmodified with the iCuda toolchain for the RTX 3060 (sm_86), measured
offline, with no GPU, and then what the built ones did on the card. The offline counts, the binaries and the
null-device runs are from build ad1336eb1654 (its record says `ad1336e`, a clean tree). The card results are from the
same binaries, in one batch on 2026-11-29 (`~/icuda-card-logs/icuda-samples/20261129-002539`), each sample run once,
under "Card run": 57 of the 62, the other 5 deliberately not run. For the 54 built earlier, the null-device runs of
ad1336eb1654 give the same exit status and the same number of launches as those of 63cdedafd547; for all 62, they are
the same as those of 8d6b5b57b92d, which differs from ad1336eb1654 only in `cudaGetErrorString`.

## Result

| Outcome | Samples |
|---|---|
| Sample directories in the checkout (each with an `add_executable`) | 197 |
| Bucket B: out of scope (needs something other than the CUDA runtime and cuBLAS, or a window, or two GPUs) | 105 |
| Bucket A: candidates (CUDA runtime and/or cuBLAS only, headless) | 92 |
| A: built (compiled and linked) | 62 |
| A: compile error | 6 |
| A: link error | 24 |
| Built, null-device run: exit 0 | 22 |
| Built, null-device run: exit 1 or 255 (failed self-check or a refused call, expected on the null device) | 37 (34 exit 1; `simpleOccupancy`, `LargeKernelParameter` and `StreamPriorities` exit 255). `interval` and `newdelete` stop at a `cudaDeviceSetLimit` the shim refuses; the refusal does not depend on the device |
| Built, null-device run: exit 2 (EXIT_WAIVED) | 3 (`simpleAWBarrier`, `reductionMultiBlockCG`: no cooperative launch; `conjugateGradientMultiBlockCG`: no managed memory) |
| Built, device code references `vprintf`, `__assertfail`, `malloc` or `free` | 4 (`simpleCooperativeGroups`, `simplePrintf`, `simpleAssert`; `newdelete`: `malloc` and `free`) |
| Run on the card (build ad1336eb1654) | 57 of the 62, each with a clean run (preflight, pids, kernel log, no error lines) |
| Card: passed the sample's own check, rc 0 | 42. The checks are the samples' own and differ in strength: `deviceQuery` runs no kernel, `radixSortThrust` checks only that the keys are sorted, `fp16ScalarProduct` compares two GPU results with each other. Each row states its check |
| Card: ran, rc 0, the sample has no check of its result | 9 (`binaryPartitionCG`, `clock`, `template`, `topologyQuery`, and the five TensorCoreGemm samples) |
| Card: waived by the sample, rc 2 | 3 (`simpleAWBarrier`, `reductionMultiBlockCG`: no cooperative launch; `conjugateGradientMultiBlockCG`: no managed memory) |
| Card: did not do its work | 2 (`simpleZeroCopy`, rc 0: no launch; `interval`, rc 1: stops at the `cudaDeviceSetLimit` the shim refuses, before any launch) |
| Card: failed the sample's own check | 1 (`simpleOccupancy`: an overflow in its host check) |
| Card: not run, deliberately | 5 (`simpleCooperativeGroups`, `simplePrintf`, `simpleAssert`, `newdelete`: device code the card's loader refuses; `cudaGraphsPerfScaling`: its kernels are given host memory the GPU cannot reach) |

So 62 of 197 samples, and 62 of the 92 candidates, build unmodified. Before the shim exported `cudaGetErrorName` the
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

Build 8d6b5b57b92d added 12 entry points, the last ones 8 samples lacked, and those 8 now build (54 to 62):

- `cudaProfilerStart` and `cudaProfilerStop`: `matrixMul`; with `cudaEventQuery`, `asyncAPI`
- `cudaDeviceGetP2PAttribute`: `topologyQuery`
- `cudaDeviceGetStreamPriorityRange` and `cudaStreamCreateWithPriority`: `StreamPriorities`
- `cudaFuncSetCacheConfig` and `cudaDeviceSetLimit`: `interval`; `cudaDeviceSetLimit` alone: `newdelete`
- `cublasSetVector` and `cublasGetVector`: `simpleCUBLAS`
- `cudaGraphInstantiateWithFlags` and `cudaGraphUpload`: `cudaGraphsPerfScaling`

Several of them answer differently from NVIDIA's runtime; each is under "Differences from upstream in what the runtime
answers" below. `cudaDeviceSetLimit` refuses every limit, so `interval` and `newdelete` link and then stop at that
call. With the method of step 4 below, `newdelete` is the only one of the 8 with an undefined device symbol (`malloc`
and `free`, one relocation each, from its kernels' device `new` and `delete`); `simpleCUBLAS` has no device code of its
own. None of the 8 names `cudaLaunchCooperativeKernel`, `cudaLaunchAttributeCooperative`, `this_grid` or `grid.sync`
in its sources, and no null run logged a cooperative refusal.

All 62 start on the null device and run to their exit without a crash or a timeout. Kernels do not execute there, so
an exit 0 says nothing about results. Several samples exit 0 after a failed check, and some never check. The "pass
criterion on hardware" column says what counts as a pass for each one.

Things the null-device runs show that matter for the card:

- **`clock` and `simpleHyperQ` take `clock_t`.** That type is `long` in the device code nvcc compiles on Linux
  (`_Z14timedReductionPKfPfPl`, `_Z8kernel_APll`) and `unsigned long` in the macOS host code
  (`_ZL14timedReductionPKfPfPm`, `_Z8kernel_APmm`). In build a393c9335820 the shim could not match the two names:
  `cudaLaunch` reported "has no device code in this process", `clock` (which checks no launch error) exited 0 and
  `simpleHyperQ` exited 1, on the null device and on the card. From build 63cdedafd547 the device compile defines
  `clock_t` as `unsigned long` too (under "Differences from upstream's CMake build" below), so the device symbols are
  `_Z14timedReductionPKfPfPm` and `_Z8kernel_APmm` and the shim's lookup finds them unchanged. On the null device
  `clock` now launches its 1 kernel and `simpleHyperQ` all 65 of its launches (3 kernels), with the same exit codes
  as before, since kernels do not execute there. On the card both now run their kernels (rows below). The only
  other device kernel name that changed among the 82 samples whose device code compiles is `graphMemoryFootprint`'s
  `clockBlock(clock_t)` (`_Z10clockBlockl` to `_Z10clockBlockm`); that sample does not link.
- **Four samples waive by design, and did on the card too.** The shim reports `cudaDevAttrCooperativeLaunch` 0, so
  `simpleAWBarrier` and `reductionMultiBlockCG` exit 2. It reports no managed memory, so
  `conjugateGradientMultiBlockCG` prints `Unified Memory not supported on this device` and exits 2. It reports
  `cudaDevAttrCanMapHostMemory` 0, so `simpleZeroCopy` exits 0 before any launch.
- **`simpleAssert` tests nothing on macOS.** It exits 0 on `uname` "Darwin" before its first CUDA call.
- **`eigenvalues` stops at a launch with a zero grid.** The grid size comes from a device result, which is 0 on the
  null device, and the shim refuses the launch (`invalid configuration argument`). On the card this path depends on
  real results.

Why the other candidates fail:

- **Link errors (24).** Every one is a runtime or cuBLAS entry point that the shim does not export. The linker reported
  no other undefined symbol. The most common missing symbols, with the number of samples each one blocks:
  - `cudaCreateChannelDesc` and `cudaCreateTextureObject` (11 each).
  - `cudaFreeArray` (8), `cudaDestroyTextureObject` (7) and `cudaMallocArray` (6).
  - Graph construction: `cudaGraphCreate` (5) and `cudaGraphAddKernelNode` (4).
  - `cudaMemcpy2D` and `cudaMemcpyToArray` (3 each).
  - One sample each lacks only `cudaStreamAddCallback` (`simpleCallback`), `cudaDeviceDisablePeerAccess`
    (`p2pBandwidthLatencyTest`) or `cublasDgetrfBatched` (`simpleCUBLAS_LU`).

  The full list per sample is in the table below.

  cuBLAS entry points missing:
  - `cublasSetMatrix`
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
   - nvcc sees `clock_t` as `unsigned long`, not glibc's `long`: `toolchain/tinycc` puts `toolchain/device-include`
     first on its include path, so the device compile is not a stock Linux one. That is the macOS host's type, so
     `clock` and `simpleHyperQ`, whose kernels take `clock_t`, get one kernel name on both sides
     ([support.md](support.md))
   - `-O2 -DNDEBUG` for host code. Upstream's README builds with plain `cmake ..`, which sets no build type, so there
     `NDEBUG` is not defined and there is no `-O3`; only a Release build has both. With `-DNDEBUG` the host-side
     `assert()` calls are compiled out in `simpleAssert` and in 14 other built samples (`mergeSort`, `eigenvalues`,
     `histogram`, `scan`, `sortingNetworks`, `dwtHaar1D`, `dxtc`, `convolutionSeparable`, `LargeKernelParameter` and
     the five TensorCoreGemm samples): a failed precondition there would not stop the run. In the TensorCoreGemm
     samples these alignment `assert`s are the only host-side checks besides the API return codes.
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
   - `cudaProfilerStart` and `cudaProfilerStop` do nothing. The header describes them as controlling "profile
     collection by the active profiling tool"; no profiling tool exists here, so there is nothing to start or stop, and
     both return `cudaSuccess` (or the sticky error of earlier work). `matrixMul` and `asyncAPI` call them around the
     work they time.
   - `cudaEventQuery` asks the driver whether the event's point on its timeline has been reached
     (`tinynv_event_query`). An event made without `cudaEventDisableTiming` is always complete by then, because its
     `cudaEventRecord` already waited for it (above). `asyncAPI` records `stop` with such an event and then counts
     `while (cudaEventQuery(stop) == cudaErrorNotReady)`: the count is 0 (`CPU executed 0 iterations while waiting for
     GPU to finish` on the null device), because the waiting happened inside `cudaEventRecord`. Under NVIDIA's
     runtime `cudaEventRecord` does not wait, so the loop runs while the GPU works. Only an untimed event can answer `cudaErrorNotReady` here.
     An event recorded into a stream capture answers `cudaErrorCapturedEvent` while that capture runs, and
     `cudaSuccess` once it has ended: the record put nothing on the event's timeline.
   - Stream priorities: the shim reports `cudaDevAttrStreamPrioritiesSupported` 0, so `cudaDeviceGetStreamPriorityRange`
     answers 0 and 0, what the header specifies for such a device, and `cudaStreamCreateWithPriority` makes an ordinary
     stream with the given flags, every priority clamped to 0. `StreamPriorities` prints `CUDA stream priority range:
     LOW: 0 to HIGH: 0`, and its "low" and "high" streams are scheduled alike; its two printed times are not compared.
   - `cudaDeviceSetLimit` refuses every limit with `cudaErrorUnsupportedLimit`, the header's code for a limit the device
     does not support, logged once per limit. For `cudaLimitStackSize` the reason is the driver: it gives each launch
     the minimum stack its cubin records (`EIATTR_MIN_STACK_SIZE`) plus 0x240 bytes a thread
     (`libicuda/src/exec/launch.c`, `tinynv_exec_run_inner`) and takes no request for more. `interval`'s kernel
     records 2072 bytes, so it would get 2648 bytes a thread, against the 8192 the sample asks for "for the non-inlined
     and recursive function calls" (its comment); whether its default path fits in 2648 was not measured. Accepting the
     call would claim a stack the driver does not give. There is no device
     `printf` FIFO, `malloc` heap or device runtime to size. The two L2 limits, `cudaLimitMaxL2FetchGranularity` and
     `cudaLimitPersistingL2CacheSize`, are refused too, although the header calls each "purely a performance hint":
     this is deliberately stricter than accepting and ignoring them, so no program is told a setting took effect. A
     value that is not a limit also returns `cudaErrorUnsupportedLimit` (the header lists `cudaErrorInvalidValue` as
     well, without saying which such a value gets). So `interval` stops at
     `cudaDeviceSetLimit(cudaLimitStackSize, 8192)` and `newdelete` at `cudaDeviceSetLimit(cudaLimitMallocHeapSize,
     128 MiB)`, before any launch, on the null device. The refusal does not depend on the device: on the card `interval` stopped at the same call
     (`newdelete` was not run there). `interval` prints
     `cudaDeviceSetLimit(cudaLimitStackSize, 8192) returned limit is not supported on this architecture (err#215)`.
   - `cudaFuncSetCacheConfig` is a preference, which the header lets the runtime ignore; the shim checks that the
     function has device code and ignores the preference.
   - `cudaGetErrorString` has a string for each of the header's 134 `cudaError` enumerators. 84 of them were added in
     build ad1336eb1654, worded from the header's descriptions and from NVIDIA's runtime as remembered; NVIDIA's
     `libcudart` was not available offline to compare against, so the wording of those 84 may differ from NVIDIA's.
   - `cudaGraphUpload` uploads nothing: it checks the executable graph and the stream and returns. The shim prepares a
     graph at its first `cudaGraphLaunch`, so an upload ahead of time has nothing to do, and the graph runs the same.
     `cudaGraphsPerfScaling`'s `upload_api_time` and `updoad_device_time` columns therefore time an empty call. On a
     stream that is capturing, the upload also returns `cudaSuccess` and adds nothing to the capture.
   - `cudaGraphInstantiateWithFlags`, like `cudaGraphInstantiate`, takes only flags 0. Any other flag returns
     `cudaErrorNotSupported`, a code the header does not list for it (it lists `cudaSuccess` and
     `cudaErrorInvalidValue`).
   - `cublasSetVector` and `cublasGetVector` are the runtime's 2D copy on the legacy stream, synchronous, with pitches
     `incx * elemSize` and `incy * elemSize`; a strided copy goes element by element. The cuBLAS header gives only their
     signatures; the argument meaning (strides in elements) and the error codes (`CUBLAS_STATUS_INVALID_VALUE` for a
     negative `n` or a non-positive `elemSize`, `incx` or `incy`, `CUBLAS_STATUS_MAPPING_ERROR` when the copy fails) follow NVIDIA's cuBLAS
     documentation, which was not available offline to check against. `simpleCUBLAS` copies with strides 1.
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
     `assert` would jump to an unpatched address on the card. A relocation against any other undefined symbol, such as
     `malloc` or `free`, fails the image (`a symbol this driver cannot resolve`, same file) when the card loads the
     module. On the null device that module loads and its kernels resolve (`newdelete`'s null run: `1 modules loaded,
     6 kernels registered, 6 resolved`).

   After the runs, the script checks that the checkout is still clean.
4. **Device printf/assert.** A check made by hand for this table, not by the script. For each built sample, every ELF
   image in the fatbins nvcc left in `work/<sample>/fat/` is read: the undefined symbols of its symbol table, and the
   relocations against them. The images are stored uncompressed (the shim reads them as plain ELF). The column says
   "none" when no image has `vprintf` or `__assertfail`, and otherwise names the symbol and says from the source
   whether the call is on the normal path. A second method, `strings -a` over the same fatbins, finds the same three
   samples. In all three the symbol has one relocation. Build 8d6b5b57b92d adds a fourth, `newdelete`, whose image has
   `malloc` and `free` undefined, with one relocation each (found by both methods); no other built sample has an
   undefined device symbol.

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

The first card run was `vectorAdd` alone: 2026-11-28, build c99e5e49b083 (before `cudaGetErrorName`), rc 0 and `Test
PASSED`; log `~/icuda-card-logs/icuda-samples/20261128-140810`, run V1. `simpleCooperativeGroups` was deliberately not
run on the card, because its kernel always calls device `printf` and the loader leaves `vprintf` unpatched. The same
holds for `simplePrintf`.

The "card result" column comes from one batch, `~/icuda-card-logs/icuda-samples/20261129-002539`, build
ad1336eb1654: 57 samples, each run once, the 6 newly built first and then the 51 run before. The batch ran to its end
and every post-run check was clean (preflight, pids, kernel log, no error lines). Its kernel-log rule excludes lines
from the Mac's video encoder driver (AppleAVE2) and the Neural Engine, by the owner's decision of 2026-11-28; three
runs had one such line (`dmmaTensorCoreGemm`, `BlackScholes`, `interval`). Each run's kernel-log window starts at the
run's start and ends at its post check, so the few seconds between two runs are in no window. For the 51 run before,
every exit status equals that of the previous batch, `20261128-222544` (build 63cdedafd547), and their output differs
from it only in the binary's path and in numbers; every line naming a pass, a failure, an error, a mismatch or a waiver
is identical, so no verdict changed.

Times, bandwidths and FLOPS that samples print are single runs, and a timed event here measures host time (see
"Differences from upstream" above). They are not performance results, and this page makes no performance claim.

`simpleOccupancy` fails on the card because of its own check, not its result. The check is `array[i] != i * i` with
`int i` (`simpleOccupancy.cu:194`). From i = 46341 the product overflows `int`, which is undefined, and clang `-O2`
computes it in 64 bits: the host object compares the loaded element, zero-extended, with a 64-bit `i * i` (`ldr w8`,
`mul x21, x20, x20`, `cmp x21, x8`). Below i = 65536 the product is below 2^32, so the card's wrapped 32-bit products
still compare equal, and every element up to 65535 matched. At i = 65536 the 64-bit product is 2^32 and the element is
0. Both sides print as `int`, hence `element 65536 expected 0 actual 0`. The first configuration reported a potential
occupancy of 33.3333%; the check fails before the second configuration, which uses
`cudaOccupancyMaxPotentialBlockSize`, runs.

Of the 8 samples first built by 8d6b5b57b92d, 6 ran in that batch:

- `matrixMul`: passed, `Result = PASS` (`matrixMul.cu:261`, every element within its relative tolerance; rc 0
  follows from it).
- `asyncAPI`: passed, rc 0 with no `Error!` line. Its exit code is `correct_output` (`asyncAPI.cu:135`, `:143`):
  every element copied back equals the value the kernel added. `CPU executed 0 iterations while waiting for GPU to
  finish` is not checked; it is 0 because a timed `cudaEventRecord` waits here (under "Differences from upstream").
- `simpleCUBLAS`: passed, `simpleCUBLAS test passed.` (`simpleCUBLAS.cpp:245-246`, relative L2 error below 1e-6
  against its host SGEMM).
- `StreamPriorities`: passed, rc 0 with no `Error in` line. Its check is two `memcmp`s
  (`StreamPriorities.cu:180-181`, `exit(-1)` on a difference): each stream's kernel copies a source buffer to a
  destination buffer, and the copy read back must equal the source. It printed `CUDA stream priority range: LOW: 0 to
  HIGH: 0`, so its two streams had the same priority; its two printed times are not compared.
- `topologyQuery`: ran, rc 0, no check. With one device it prints only `GPU0 <-> CPU:` and `* Atomic Supported: no`
  and returns 0 (`topologyQuery.cu:77`).
- `interval`: did not do its work, rc 1. It stops at `cudaDeviceSetLimit(cudaLimitStackSize, 8192) returned limit is
  not supported on this architecture (err#215)` before any launch, as on the null device. Its own check
  (`checkAgainstHost`) never ran, so this is neither a pass nor a failed check.

Two were deliberately not run:

- `newdelete`: its device code calls `malloc` and `free`, which the card's loader refuses (step 3 of "Method"). It
  would stop at `cudaDeviceSetLimit` before any launch in any case, as on the null device.
- `cudaGraphsPerfScaling`: its `waitWithTimeout` kernels store through pointers into `cudaMallocHost` memory
  (`&hostData->timeElapsed` and the other fields). libicuda allocates that memory with `posix_memalign`
  (`tinynv_host_alloc`, `libicuda/src/drv/tinynv.c`) and maps none of it into the GPU's address space, and the shim
  reports `cudaDevAttrCanMapHostMemory` and `cudaDevAttrUnifiedAddressing` 0. Nothing checks a kernel's pointer
  arguments: the shim copies their bytes (`launch_args`, `shim/cudart/cudart_api.c`) and libicuda writes them into the
  launch's constant buffer (`libicuda/src/exec/launch.c`). On the card those stores would go to whatever the host
  address means as a GPU virtual address. Unmapped, that should be an MMU fault, which from the code would
  surface at a later submit that polls the GSP or when the wait gives up (`libicuda/src/exec/timeline.c`). Inside a
  mapped range of the process's GPU address space, which the address allocator places from 0x1000000000 over 2^44
  bytes (`libicuda/src/bringup/mmu.c`) and which also holds libicuda's own kernel images and rings, it is a silent
  store into that memory. Which of the two would happen was not determined, and neither was measured.

For each built sample:

1. Run `bin/<name>` with no arguments (upstream's `test_args.json` lists none of the 62) and with its working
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
| asyncAPI | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (1 launch) | none | exit 0 if every element of `a` equals `value` after the increment kernel (`correct_output`, which prints `Error! data[i] = ...` at the first mismatch). Its `cudaEventQuery` loop counts 0 here (`CPU executed 0 iterations ...`), because the timed `cudaEventRecord` of `stop` already waited; the count and the times are printed, not checked | `bin/asyncAPI` | passed its own check, rc 0 (no pass line: the exit status is `correct_output`; `CPU executed 0 iterations while waiting for GPU to finish` is not checked) |
| clock | 0_Introduction | A | runtime | built | - | exit 0 (1 launch) | none | no host-side check: exit 0 and `Average clocks/block = ...`. The host registers `_ZL14timedReductionPKfPfPm` (`clock_t` is `unsigned long` on macOS). From build 63cdedafd547 the device symbol is `_Z14timedReductionPKfPfPm` too, because the device compile defines `clock_t` the same way; in a393c9335820 it was `...Pl` (glibc's `long`), the launch failed and the sample, which checks no launch error, still exited 0. It returns `EXIT_SUCCESS` unconditionally and compares nothing: the reduction's output is never read back | `bin/clock` | ran, rc 0; the sample does not check its result (`Average clocks/block = 2403.546875` is a figure, not a check; its 1 kernel resolved) |
| clock_nvrtc | 0_Introduction | B: NVRTC and the driver API (cuModuleLoadData, cuLaunchKernel) | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| cudaOpenMP | 0_Introduction | B: OpenMP host runtime (not part of the toolchain) | runtime, openmp | out of scope | - | not run | - | - | - | not run |
| fp16ScalarProduct | 0_Introduction | A | runtime, fp16 | built | - | exit 0 (2 launches) | none | exit 0 and `&&&& fp16ScalarProduct PASSED` (the native and intrinsic results agree; on the null device both are 0, so PASSED there means nothing) | `bin/fp16ScalarProduct` | passed its own check, rc 0 |
| matrixMul | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (301 launches) | none | exit 0 and `Result = PASS`: every element of C within a relative error of 1e-6 of `dimsA.x * valB` (`Error! Matrix[...]` lines, `Result = FAIL` and exit 1 otherwise). The profiler calls around the timed loop do nothing here | `bin/matrixMul` | passed its own check, rc 0 (`Result = PASS`) |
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
| simpleHyperQ | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (65 launches) | none | exit 0 only if `a[0] >= total_clocks`: the `sum` kernel adds up the clocks that 32 `kernel_A`/`kernel_B` launches spun. All three kernels take `clock_t`. The host registers `_Z3sumPmi`, `_Z8kernel_APmm` and `_Z8kernel_BPmm`; from build 63cdedafd547 the device symbols are the same (in a393c9335820 they were `_Z3sumPli`, `_Z8kernel_APll` and `_Z8kernel_BPll`, and none resolved). On this arm64 host each kernel spins `kernel_time * (clockRate / 100)` clocks (the `__aarch64__` branch), 177,700 at the shim's 1,777,000 kHz, so `total_clocks` is 11,372,800. The printed times are not checked | `bin/simpleHyperQ` | passed its own check, rc 0 (all 3 kernels resolved; `Measured time for sample = 0.022s` is host time and not checked, so it says nothing about concurrency) |
| simpleIPC | 0_Introduction | B: cudaIpc* between forked processes (Linux/Windows only) | ipc, multi-process | out of scope | - | not run | - | - | - | not run |
| simpleLayeredTexture | 0_Introduction | A | runtime, texture, 3d-memcpy | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMalloc3DArray`, `cudaMemcpy3D` | not run | - | - | - | not run |
| simpleMPI | 0_Introduction | B: MPI | mpi | out of scope | - | not run | - | - | - | not run |
| simpleMultiCopy | 0_Introduction | A | runtime, event-timing | built | - | exit 1 (22 launches) | none | exit 0 (the host compares every output element of the 4 streams with 1 and exits 1 on a mismatch; no pass line) | `bin/simpleMultiCopy` | passed its own check, rc 0 (no pass line: the exit status is the check) |
| simpleMultiGPU | 0_Introduction | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 if the GPU and CPU sums differ by less than 1e-5 relative (`Relative difference: ...`); on this machine it prints `CUDA-capable device count: 1` and computes with 1 GPU | `bin/simpleMultiGPU` | passed its own check, rc 0 (`Relative difference: 1.153153E-07`) |
| simpleOccupancy | 0_Introduction | A | runtime, occupancy, event-timing | built | - | exit 255 (1 launch) | none | exit 0 if every element is `i * i` after the `square` kernel, first with 32 threads per block, then with the block size `cudaOccupancyMaxPotentialBlockSize` suggests; `Test failed` and exit -1 (rc 255) otherwise. The host check `array[i] != i * i` overflows `int` from i = 46341 (`simpleOccupancy.cu:194`), see "Card run" | `bin/simpleOccupancy` | failed, rc 255 (`element 65536 expected 0 actual 0`, then `Test failed`): the sample's own overflow under clang `-O2`, not a wrong result; the second configuration was not reached |
| simpleP2P | 0_Introduction | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p | out of scope | - | not run | - | - | - | not run |
| simplePitchLinearTexture | 0_Introduction | A | runtime, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaMallocArray`, `cudaMallocPitch`, `cudaMemcpy2D`, `cudaMemcpyToArray`, `cudaMemset2D` | not run | - | - | - | not run |
| simplePrintf | 0_Introduction | A | runtime, device-printf | built | - | exit 0 (1 launch) | referenced (`vprintf`): normal path, every thread of the kernel prints | no host-side check: exit 0; the kernel's device printf lines (`[b, t]:\t\tValue is:10`) are the test | `bin/simplePrintf` | not run: deliberately, its kernel always calls device printf |
| simpleStreams | 0_Introduction | A | runtime, host-register, event-timing | built | - | exit 1 (501 launches) | none | exit 0 if every element is `c * nreps * niterations` (`correct_data` prints the first mismatch, and the sample exits 1) | `bin/simpleStreams` | passed its own check, rc 0 (no mismatch line: the exit status is the check) |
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
| deviceQuery | 1_Utilities | A | runtime, p2p | built | - | exit 0 (0 launches) | no device code | exit 0 and `Result = PASS`: the device count query succeeded and found a device. No kernel runs, and the printed properties are not compared with anything | `bin/deviceQuery` | passed its own check, rc 0 (`Result = PASS`; its `CUDA Driver Version = 13.0` is the shim's `CUDART_VERSION`) |
| deviceQueryDrv | 1_Utilities | B: driver API | driver-api | out of scope | - | not run | - | - | - | not run |
| topologyQuery | 1_Utilities | A | runtime, p2p | built | - | exit 0 (0 launches) | none (no kernels) | no check: it prints the attributes of each pair of different devices, of which there is none with one device, so `cudaDeviceGetP2PAttribute` is never called, then `GPU0 <-> CPU:` and `* Atomic Supported: no` (`cudaDevAttrHostNativeAtomicSupported` is 0), and returns 0 | `bin/topologyQuery` | ran, rc 0; the sample does not check its result (it prints `GPU0 <-> CPU:` and `* Atomic Supported: no`) |
| boxFilter | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| convolutionSeparable | 2_Concepts_and_Techniques | A | runtime, symbols | built | - | exit 1 (34 launches) | none | exit 0 and `Test passed` (relative L2 norm of the GPU result against the CPU's at most 1e-6). Its host `assert`s on the image and block sizes are compiled out (`-DNDEBUG`) | `bin/convolutionSeparable` | passed its own check, rc 0 (`Relative L2 norm: 0.000000E+00`, `Test passed`) |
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
| interval | 2_Concepts_and_Techniques | A | runtime, event-timing, func-attrs | built | - | exit 1 (0 launches); `cudaDeviceSetLimit(0, 8192)` refused | none | exit 0 if the GPU's intervals and counts match the CPU (Boost) reference (`checkAgainstHost`). Here it cannot get that far: `CHECKED_CALL(cudaDeviceSetLimit(cudaLimitStackSize, 8192))` gets `cudaErrorUnsupportedLimit` (printed as `limit is not supported on this architecture (err#215)`) and it exits 1 before any launch; the refusal does not depend on the device, and the card run stopped there too | `bin/interval` | did not do its work, rc 1: stopped at `cudaDeviceSetLimit(cudaLimitStackSize, 8192)` before any launch |
| MC_EstimatePiInlineP | 2_Concepts_and_Techniques | A | runtime, curand-device | built | - | exit 0 (2 launches) | none | no `computed result ... does not match expected result` line; it exits 0 on a mismatch too | `bin/MC_EstimatePiInlineP` | passed its own check, rc 0 (no PASSED line; pi 3.140440, relative error 3.7e-4) |
| MC_EstimatePiInlineQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandGetDirectionVectors32) | curand | out of scope | - | not run | - | - | - | not run |
| MC_EstimatePiP | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | - | not run |
| MC_EstimatePiQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | - | not run |
| MC_SingleAsianOptionP | 2_Concepts_and_Techniques | A | runtime, curand-device | built | - | exit 0 (3 launches) | none | no `computed result ... does not match expected result` line; it exits 0 on a mismatch too | `bin/MC_SingleAsianOptionP` | passed its own check, rc 0 (no PASSED line; value 5.17636 against the expected 5.16253) |
| particles | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| radixSortThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | built | - | exit 0 (600 launches) | none | `Test passed` if the sorted keys are in order (`thrust::is_sorted` on the host; the values are not checked). The exit status is 0 either way: `main` prints the verdict and returns nothing | `bin/radixSortThrust` | passed its own check, rc 0 (`Test passed`) |
| reduction | 2_Concepts_and_Techniques | A | runtime | built | - | exit 0 (201 launches) | none | `Test passed`; it exits 0 on a failure too | `bin/reduction` | passed its own check, rc 0 |
| reductionMultiBlockCG | 2_Concepts_and_Techniques | A | runtime, coop-launch, occupancy | built | - | exit 2 (0 launches) | none | waives, as simpleAWBarrier: `Waiving the run`, exit 2, on the card too | `bin/reductionMultiBlockCG` | waived by the sample, rc 2 (no cooperative launch) |
| scalarProd | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (1 launch) | none | exit 0 and `Test passed` | `bin/scalarProd` | passed its own check, rc 0 |
| scan | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (3300 launches) | none | exit 0 and every `...Results Match` (`DON'T Match` on a failure) | `bin/scan` | passed its own check, rc 0 |
| segmentationTreeThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | built | - | exit 1 (38 launches) | none | exit 0 if `level_00.ppm` and `level_09.ppm` match `data/ref_00.ppm` and `data/ref_09.ppm` (`sdkComparePPM`, epsilon 5, threshold 0.15); no pass line | `bin/segmentationTreeThrust` | passed its own check, rc 0 (no pass line); the two of the images the run wrote are byte-identical to the references |
| shfl_scan | 2_Concepts_and_Techniques | A | runtime, event-timing | built | - | exit 1 (5 launches) | none | exit 0 if the scan's CPU check finds no difference and the integral image's last element is w*h | `bin/shfl_scan` | passed its own check, rc 0 (`CPU verify result diff (GPUvsCPU) = 0`, `CheckSum: 2073600, (expect 1920x1080=2073600)`) |
| sortingNetworks | 2_Concepts_and_Techniques | A | runtime | built | - | exit 1 (290 launches) | none | exit 0 and `OK` lines (`***corrupted!!!***` on a failure) | `bin/sortingNetworks` | passed its own check, rc 0 |
| streamOrderedAllocation | 2_Concepts_and_Techniques | A | runtime, mempool, event-timing | link error | missing: `cudaDeviceGetDefaultMemPool`, `cudaFreeAsync`, `cudaMallocAsync`, `cudaMemPoolSetAttribute` | not run | - | - | - | not run |
| streamOrderedAllocationIPC | 2_Concepts_and_Techniques | B: memory-pool IPC between forked processes (Linux only), driver API | ipc, multi-process, driver-api, mempool | out of scope | - | not run | - | - | - | not run |
| streamOrderedAllocationP2P | 2_Concepts_and_Techniques | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p, mempool | out of scope | - | not run | - | - | - | not run |
| threadFenceReduction | 2_Concepts_and_Techniques | A | runtime, symbols | built | - | exit 1 (101 launches) | none | exit 0 if the GPU and CPU sums differ by less than its threshold (`GPU result = ...`, `CPU result = ...`) | `bin/threadFenceReduction` | passed its own check, rc 0 (`GPU result = 0.062209397554`, `CPU result = 0.062209397554`) |
| threadMigration | 2_Concepts_and_Techniques | B: driver API (contexts moved between threads) | driver-api | out of scope | - | not run | - | - | - | not run |
| bf16TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | no host-side check: `CPU_DEBUG` is 0, so the CPU reference and the comparison are not compiled; it prints a time and a throughput figure. Its only host checks besides the API return codes, `assert`s on the 128-byte alignment of the four buffers, are compiled out (`-DNDEBUG`) | `bin/bf16TensorCoreGemm` | ran, rc 0; the sample does not check its result (its last line, `TFLOPS: ...`, is a figure, not a check) |
| binaryPartitionCG | 3_CUDA_Features | A | runtime, occupancy | built | - | exit 0 (1 launch) | none | no host-side check: exit 0 and `...Done.`; the printed counts and sums are not compared with anything | `bin/binaryPartitionCG` | ran, rc 0; the sample does not check its result |
| bindlessTexture | 3_CUDA_Features | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| cdpAdvancedQuicksort | 3_CUDA_Features | A | runtime, cdp, thrust, event-timing | compile error | cdpAdvancedQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(263): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(275): error: k | not run | - | - | - | not run |
| cdpBezierTessellation | 3_CUDA_Features | A | runtime, cdp | compile error | BezierLineCDP.cu (device): /ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLineCDP.cu(105): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLine | not run | - | - | - | not run |
| cdpQuadtree | 3_CUDA_Features | A | runtime, cdp, thrust | compile error | cdpQuadtree.cu (device): /ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu(540): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu". | not run | - | - | - | not run |
| cdpSimplePrint | 3_CUDA_Features | A | runtime, cdp, device-printf | compile error | cdpSimplePrint.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu(91): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu". | not run | - | - | - | not run |
| cdpSimpleQuicksort | 3_CUDA_Features | A | runtime, cdp | compile error | cdpSimpleQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(115): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(123): error: kernel laun | not run | - | - | - | not run |
| cudaCompressibleMemory | 3_CUDA_Features | B: driver API (cuMemCreate with compression) | driver-api | out of scope | - | not run | - | - | - | not run |
| cudaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | no host-side check: `CPU_DEBUG` is 0, so the CPU reference and the comparison are not compiled; it prints a time and a throughput figure. Its only host checks besides the API return codes, `assert`s on the 128-byte alignment of the four buffers, are compiled out (`-DNDEBUG`) | `bin/cudaTensorCoreGemm` | ran, rc 0; the sample does not check its result (its last line, `TFLOPS: ...`, is a figure, not a check) |
| dmmaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | no host-side check: `CPU_DEBUG` is 0, so the CPU reference and the comparison are not compiled; it prints a time and a throughput figure. Its only host checks besides the API return codes, `assert`s on the 128-byte alignment of the four buffers, are compiled out (`-DNDEBUG`) | `bin/dmmaTensorCoreGemm` | ran, rc 0; the sample does not check its result (its last line, `FP64 TFLOPS: ...`, is a figure, not a check) |
| globalToShmemAsyncCopy | 3_CUDA_Features | A | runtime, async-copy, event-timing | compile error | globalToShmemAsyncCopy.cu (host): Samples/3_CUDA_Features/globalToShmemAsyncCopy/globalToShmemAsyncCopy.cu:543:89: error: initialization is not supported for __shared__ variables 1 error generated when compiling for host. | not run | - | - | - | not run |
| graphConditionalNodes | 3_CUDA_Features | A | runtime, graphs, graph-conditional | link error | missing: `cudaGraphAddNode`, `cudaGraphConditionalHandleCreate`, `cudaGraphCreate`, `cudaStreamBeginCaptureToGraph`, `cudaStreamGetCaptureInfo`, `cudaStreamUpdateCaptureDependencies` | not run | - | - | - | not run |
| graphMemoryFootprint | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaDeviceGetGraphMemAttribute`, `cudaDeviceGraphMemTrim`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphCreate` | not run | - | - | - | not run |
| graphMemoryNodes | 3_CUDA_Features | A | runtime, graphs, mempool, managed | link error | missing: `cudaFreeAsync`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphAddMemcpyNode1D`, `cudaGraphCreate`, `cudaMallocAsync` | not run | - | - | - | not run |
| immaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | no host-side check: `CPU_DEBUG` is 0, so the CPU reference and the comparison are not compiled; it prints a time and a throughput figure. Its only host checks besides the API return codes, `assert`s on the 128-byte alignment of the four buffers, are compiled out (`-DNDEBUG`) | `bin/immaTensorCoreGemm` | ran, rc 0; the sample does not check its result (its last line, `TOPS: ...`, is a figure, not a check) |
| jacobiCudaGraphs | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphCreate`, `cudaGraphExecKernelNodeSetParams` | not run | - | - | - | not run |
| memMapIPCDrv | 3_CUDA_Features | B: driver API memory-map IPC between processes | driver-api, ipc, multi-process | out of scope | - | not run | - | - | - | not run |
| newdelete | 3_CUDA_Features | A | runtime, device-heap | built | - | exit 1 (0 launches); `cudaDeviceSetLimit(2, 134217728)` refused | referenced (`malloc`, `free`): normal path, its kernels use device `new` and `delete` | exit 0 and `Test Summary: 3/3 succesfully run` if all three container tests print `OK`. Here it exits 1 at `cudaDeviceSetLimit(cudaLimitMallocHeapSize, 128 MiB)` (`cudaErrorUnsupportedLimit`) before any launch | `bin/newdelete` | not run, deliberately: the card's loader refuses `malloc`/`free` |
| ptxjit | 3_CUDA_Features | B: driver API (cuLinkCreate, PTX JIT) | driver-api | out of scope | - | not run | - | - | - | not run |
| simpleCudaGraphs | 3_CUDA_Features | A | runtime, graphs, host-callback | link error | missing: `cudaGraphAddHostNode`, `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphClone`, `cudaGraphCreate`, `cudaLaunchHostFunc` | not run | - | - | - | not run |
| StreamPriorities | 3_CUDA_Features | A | runtime, stream-priority, event-timing | built | - | exit 255 (4 launches) | none | exit 0 if both streams' copy kernels reproduced their sources (`memcmp`; otherwise `Error in main at ...:180` and `exit(-1)`, rc 255). It prints `CUDA stream priority range: LOW: 0 to HIGH: 0` here, so both streams have the same priority; the two elapsed times it prints are not compared | `bin/StreamPriorities` | passed its own check, rc 0 (no pass line: the two `memcmp`s; `CUDA stream priority range: LOW: 0 to HIGH: 0`) |
| tf32TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | built | - | exit 0 (1 launch) | none | no host-side check: `CPU_DEBUG` is 0, so the CPU reference and the comparison are not compiled; it prints a time and a throughput figure. Its only host checks besides the API return codes, `assert`s on the 128-byte alignment of the four buffers, are compiled out (`-DNDEBUG`) | `bin/tf32TensorCoreGemm` | ran, rc 0; the sample does not check its result (its last line, `TFLOPS: ...`, is a figure, not a check) |
| warpAggregatedAtomicsCG | 3_CUDA_Features | A | runtime | built | - | exit 0 (3 launches) | none | `Warp Aggregated Atomics PASSED`; it exits 0 after `FAILED` too | `bin/warpAggregatedAtomicsCG` | passed its own check, rc 0 |
| batchCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgemmBatched`, `cublasDgemm_v2`, `cublasSetMatrix` | not run | - | - | - | not run |
| boxFilterNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| cannyEdgeDetectorNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | - | not run |
| conjugateGradient | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas | out of scope | - | not run | - | - | - | not run |
| conjugateGradientCudaGraphs | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas, graphs | out of scope | - | not run | - | - | - | not run |
| conjugateGradientMultiBlockCG | 4_CUDA_Libraries | A | runtime, coop-launch, managed, occupancy, event-timing | built | - | exit 2 (0 launches) | none | waives (exit 2) without managed memory, which the shim does not report; otherwise exit 0 and `&&&& conjugateGradientMultiBlockCG PASSED` if the residual is below 1e-5 | `bin/conjugateGradientMultiBlockCG` | waived by the sample, rc 2 (`Unified Memory not supported on this device`, on stderr) |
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
| matrixMulCUBLAS | 4_CUDA_Libraries | A | runtime, cublas, event-timing | built | - | exit 1 (31 launches) | no device code | exit 0 and `Comparing CUBLAS Matrix Multiply with CPU results: PASS` | `bin/matrixMulCUBLAS` | passed its own check, rc 0 (`Comparing CUBLAS Matrix Multiply with CPU results: PASS`) |
| MersenneTwisterGP11213 | 4_CUDA_Libraries | B: cuRAND host library | curand | out of scope | - | not run | - | - | - | not run |
| nvJPEG | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | - | not run |
| nvJPEG_encoder | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | - | not run |
| oceanFFT | 4_CUDA_Libraries | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | - | not run |
| randomFog | 4_CUDA_Libraries | B: cuRAND and OpenGL/GLUT | curand, opengl, glut | out of scope | - | not run | - | - | - | not run |
| simpleCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | built | - | exit 1 (1 launch) | no device code | exit 0 and `simpleCUBLAS test passed.` if the relative L2 error of `cublasSgemm` (275x275, alpha 1, beta 0) against a host SGEMM is below 1e-6; `simpleCUBLAS test failed.` and exit 1 otherwise | `bin/simpleCUBLAS` | passed its own check, rc 0 (`simpleCUBLAS test passed.`) |
| simpleCUBLAS_LU | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgetrfBatched` | not run | - | - | - | not run |
| simpleCUBLASXT | 4_CUDA_Libraries | A | runtime, cublas, cublasXt | link error | missing: `cublasXtCreate`, `cublasXtDestroy`, `cublasXtDeviceSelect`, `cublasXtSetBlockDim`, `cublasXtSgemm` | not run | - | - | - | not run |
| simpleCUFFT | 4_CUDA_Libraries | B: cuFFT | cufft | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_2d_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_callback | 4_CUDA_Libraries | B: cuFFT (static, with device callbacks) | cufft | out of scope | - | not run | - | - | - | not run |
| simpleCUFFT_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | - | not run |
| watershedSegmentationNPP | 4_CUDA_Libraries | B: NPP | npp | out of scope | - | not run | - | - | - | not run |
| bicubicTexture | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| bilateralFilter | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| binomialOptions | 5_Domain_Specific | A | runtime, symbols | built | - | exit 1 (1 launch) | none | exit 0 and `Test passed` if the L1 norm of the last comparison (GPU against the CPU binomial tree) is at most 5e-4 | `bin/binomialOptions` | passed its own check, rc 0 (`L1 norm: 2.727306E-08`, `Test passed`) |
| binomialOptions_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| BlackScholes | 5_Domain_Specific | A | runtime | built | - | exit 1 (512 launches) | none | exit 0 and `Test passed` | `bin/BlackScholes` | passed its own check, rc 0 |
| BlackScholes_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | - | not run |
| convolutionFFT2D | 5_Domain_Specific | B: cuFFT | cufft | out of scope | - | not run | - | - | - | not run |
| dwtHaar1D | 5_Domain_Specific | A | runtime | built | - | exit 0 (3 launches) | none | `Test success!`; it exits 0 after `Test failure!` too | `bin/dwtHaar1D` | passed its own check, rc 0 |
| dxtc | 5_Domain_Specific | A | runtime | built | - | exit 1 (2 launches) | none | exit 0 and `Test passed`. The sample never copies to its `__constant__ kColorMetric` from the host; the null-device log of 63cdedafd547 has no `__cudaRegisterVar` line (the variable is registered, not stubbed) | `bin/dxtc` | passed its own check, rc 0 (`RMS(reference, result) = 0.000000`), as in the earlier batches (c454a3bca902, which still logged `kColorMetric` as a stub, and a393c9335820) |
| fastWalshTransform | 5_Domain_Specific | A | runtime | built | - | exit 0 (22 launches) | none | `Test passed`; it exits 0 after `Test failed!` too | `bin/fastWalshTransform` | passed its own check, rc 0 |
| FDTD3d | 5_Domain_Specific | A | runtime, symbols, event-timing | built | - | exit 1 (5 launches) | none | exit 0 if every point of the GPU result is within 0.0001 of the CPU reference (`compareData` prints `Data error at point ...` and fails otherwise); no pass line | `bin/FDTD3d` | passed its own check, rc 0 (`CompareData (tolerance 0.000100)...` and no `Data error` line) |
| fluidsGL | 5_Domain_Specific | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | - | not run |
| HSOpticalFlow | 5_Domain_Specific | A | runtime, texture | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject` | not run | - | - | - | not run |
| Mandelbrot | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| marchingCubes | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| MonteCarloMultiGPU | 5_Domain_Specific | B: cuRAND host library (curandCreateGeneratorHost) | curand | out of scope | - | not run | - | - | - | not run |
| nbody | 5_Domain_Specific | B: OpenGL/GLUT window (also with -benchmark), OpenMP | opengl, glut, openmp | out of scope | - | not run | - | - | - | not run |
| NV12toBGRandResize | 5_Domain_Specific | A | runtime, managed, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaMemcpy2D` | not run | - | - | - | not run |
| p2pBandwidthLatencyTest | 5_Domain_Specific | A | runtime, p2p, event-timing | link error | missing: `cudaDeviceDisablePeerAccess` | not run | - | - | - | not run |
| postProcessGL | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | - | not run |
| quasirandomGenerator | 5_Domain_Specific | A | runtime, symbols | built | - | exit 1 (42 launches) | none | exit 0 if the L1 norm of the last comparison (the inverse cumulative normal) is below 1e-6 | `bin/quasirandomGenerator` | passed its own check, rc 0 (`L1 norm: 7.275964E-12`, then `L1 norm: 9.439909E-08`) |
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
| cudaGraphsPerfScaling | 6_Performance | A | runtime, graphs, event-timing | built | - | exit 0 (213 launches) | none | no check: it prints one CSV line of timings (graph of length 20, width 1), then `Test passed` unconditionally (`cudaGraphPerfScaling.cu:437`), and returns 0; it checks no return code and compares no result. Its `upload_*` columns time a `cudaGraphUpload` that does nothing here | `bin/cudaGraphsPerfScaling` | not run, deliberately: its kernels store into `cudaMallocHost` memory the GPU cannot reach (see "Card run") |
| LargeKernelParameter | 6_Performance | A | runtime, symbols | built | - | exit 255 (1 launch) | none | exit 0 and `Test passed!` if both kernels (a 4 KB parameter list, the excess copied with `cudaMemcpyToSymbol`, and a 32,764-byte one) return the expected sum. Its `assert(copied_params)` is compiled out (`-DNDEBUG`) | `bin/LargeKernelParameter` | passed its own check, rc 0 (`Test passed!`) |
| transpose | 6_Performance | A | runtime, event-timing | built | - | exit 1 (808 launches) | none | exit 0 and `Test passed` (each kernel's output is compared with a host transpose; `*** ... kernel FAILED ***` otherwise) | `bin/transpose` | passed its own check, rc 0 (`Test passed`) |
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
