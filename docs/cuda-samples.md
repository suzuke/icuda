# NVIDIA cuda-samples on iCuda: offline build triage

How many of NVIDIA's own CUDA samples build unmodified with the iCuda toolchain for the RTX 3060 (sm_86), measured
offline, with no GPU. **No sample has been run on the card.** The "card result" column says "not run" on every row, and
nothing here says how a sample behaves on hardware.

## Result

| Outcome | Samples |
|---|---|
| Sample directories in the checkout (each with an `add_executable`) | 197 |
| Bucket B: out of scope (needs something other than the CUDA runtime and cuBLAS, or a window, or two GPUs) | 105 |
| Bucket A: candidates (CUDA runtime and/or cuBLAS only, headless) | 92 |
| A: built (compiled and linked) | 2 |
| A: compile error | 6 |
| A: link error | 84 |
| Built, null-device run: exit 0 | 1 (`simpleCooperativeGroups`) |
| Built, null-device run: exit 1 (failed self-check, expected on the null device) | 1 (`vectorAdd`) |

So 2 of 197 samples, and 2 of the 92 candidates, build unmodified. Both start on the null device and reach their kernel
launch without crashing.

Why the other candidates fail:

- **Link errors (84).** Every one is a runtime or cuBLAS entry point that the shim does not export. The linker reported
  no other undefined symbol. The most common missing symbols, with the number of samples each one blocks:
  - `cudaGetErrorName` (82). The samples' `Common/helper_cuda.h` calls it from `checkCudaErrors`. For 29 samples
    it is the only missing symbol. Whether those samples would then link and pass has not been checked.
  - `cudaEventCreate` and `cudaEventElapsedTime` (25 each).
  - `cudaStreamCreate` (12).
  - `cudaCreateChannelDesc` and `cudaCreateTextureObject` (11 each).
  - `cudaFreeArray` (8), `cudaDestroyTextureObject` (7), `cudaMemcpyToSymbol` (7) and `cudaMallocArray` (6).
  - Graph construction: `cudaGraphCreate` (5) and `cudaGraphAddKernelNode` (4).
  - `cudaDriverGetVersion` (4), and `cudaDeviceSetLimit`, `cudaMemcpy2D` and `cudaMemcpyToArray` (3 each).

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
   - `-O2` instead of `-O3`
   - `simpleAssert`'s host half keeps `-DNDEBUG`. Upstream drops it from the CUDA flags; nvcc does not get it either
     way.
3. **Null-device run.** The script runs each built sample once in a fresh copy of its sample directory, never inside
   the checkout, under `env -i PATH=/usr/bin:/bin ICUDA_NULL_DEVICE=1`. So `TINYNV_SOCKET` is unset and nothing
   reaches a GPU or icudad. stdin is `/dev/null` and there is a 60 s alarm. It records:
   - the exit status
   - the number of `tinynv: would launch` lines
   - the first shim or driver warning

   Kernels do not execute on the null device, so a failed self-check is expected there. Two more limits:
   - The null device reports a compute 12.0 profile (`shim/cudart/cudart.c:131`), so capability checks do not behave as
     they would on the card.
   - The driver loader leaves device `printf` (`vprintf`) unresolved (`libicuda/src/bringup/image.c:333`). Whether
     kernel `printf` output appears on the card has not been checked.

   After the runs, the script checks that the checkout is still clean.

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

With it, all 10 reach the link step, and each then fails on missing shim symbols. No shim API was added, and no sample
source was changed.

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

## Card run (for later; not done)

For each built sample:

1. Run `bin/<name>` with no arguments (upstream's `test_args.json` gives none for either) and with its working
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

| sample | category | bucket | needs | offline build | first error | null device | pass criterion on hardware | card command | card result |
|---|---|---|---|---|---|---|---|---|---|
| asyncAPI | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaEventQuery`, `cudaGetErrorName`, `cudaProfilerStart`, `cudaProfilerStop` | not run | - | - | not run |
| clock | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| clock_nvrtc | 0_Introduction | B: NVRTC and the driver API (cuModuleLoadData, cuLaunchKernel) | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| cudaOpenMP | 0_Introduction | B: OpenMP host runtime (not part of the toolchain) | runtime, openmp | out of scope | - | not run | - | - | not run |
| fp16ScalarProduct | 0_Introduction | A | runtime, fp16 | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| matrixMul | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaProfilerStart`, `cudaProfilerStop` | not run | - | - | not run |
| matrixMul_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| matrixMulDrv | 0_Introduction | B: driver API (cuInit, cuModuleLoad, cuLaunchKernel) | driver-api | out of scope | - | not run | - | - | not run |
| matrixMulDynlinkJIT | 0_Introduction | B: driver API loaded at run time from libcuda (dlopen), PTX JIT | driver-api | out of scope | - | not run | - | - | not run |
| mergeSort | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleAssert | 0_Introduction | A | runtime, device-assert | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleAssert_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| simpleAtomicIntrinsics | 0_Introduction | A | runtime, atomics | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleAtomicIntrinsics_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| simpleAttributes | 0_Introduction | A | runtime, stream-attrs | link error | missing: `cudaCtxResetPersistingL2Cache`, `cudaDeviceSetLimit`, `cudaGetErrorName`, `cudaStreamCreate`, `cudaStreamSetAttribute` | not run | - | - | not run |
| simpleAWBarrier | 0_Introduction | A | runtime, coop-launch, occupancy, async-copy | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleCallback | 0_Introduction | A | runtime, host-callback, host-threads | link error | missing: `cudaGetErrorName`, `cudaStreamAddCallback`, `cudaStreamCreate` | not run | - | - | not run |
| simpleCooperativeGroups | 0_Introduction | A | runtime | built | - | exit 0 (1 launch) | exit 0 and `...Done.`; no host-side check: the sums are printed by the kernel (device printf) as `Sum of all ranks 0..63 in threadBlockGroup is 2016 (expected 2016)` and four `... tiledPartition16 group is ...` lines | `bin/simpleCooperativeGroups` | not run |
| simpleCubemapTexture | 0_Introduction | A | runtime, texture, 3d-memcpy | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMalloc3DArray`, `cudaMemcpy3D` | not run | - | - | not run |
| simpleCUDA2GL | 0_Introduction | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| simpleDrvRuntime | 0_Introduction | B: driver API (cuModuleLoadData, cuLaunchKernel) | driver-api, runtime | out of scope | - | not run | - | - | not run |
| simpleHyperQ | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaStreamCreate` | not run | - | - | not run |
| simpleIPC | 0_Introduction | B: cudaIpc* between forked processes (Linux/Windows only) | ipc, multi-process | out of scope | - | not run | - | - | not run |
| simpleLayeredTexture | 0_Introduction | A | runtime, texture, 3d-memcpy | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMalloc3DArray`, `cudaMemcpy3D` | not run | - | - | not run |
| simpleMPI | 0_Introduction | B: MPI | mpi | out of scope | - | not run | - | - | not run |
| simpleMultiCopy | 0_Introduction | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaStreamCreate` | not run | - | - | not run |
| simpleMultiGPU | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName`, `cudaStreamCreate` | not run | - | - | not run |
| simpleOccupancy | 0_Introduction | A | runtime, occupancy, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| simpleP2P | 0_Introduction | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p | out of scope | - | not run | - | - | not run |
| simplePitchLinearTexture | 0_Introduction | A | runtime, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray`, `cudaMallocPitch`, `cudaMemcpy2D`, `cudaMemcpyToArray`, `cudaMemset2D` | not run | - | - | not run |
| simplePrintf | 0_Introduction | A | runtime, device-printf | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleStreams | 0_Introduction | A | runtime, host-register, event-timing | link error | missing: `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaStreamCreate` | not run | - | - | not run |
| simpleSurfaceWrite | 0_Introduction | A | runtime, texture, surface | link error | missing: `cudaCreateChannelDesc`, `cudaCreateSurfaceObject`, `cudaCreateTextureObject`, `cudaDestroySurfaceObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray` | not run | - | - | not run |
| simpleTemplates | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleTexture | 0_Introduction | A | runtime, texture | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray`, `cudaMemcpyToArray` | not run | - | - | not run |
| simpleTexture3D | 0_Introduction | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| simpleTextureDrv | 0_Introduction | B: driver API | driver-api | out of scope | - | not run | - | - | not run |
| simpleVoteIntrinsics | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| simpleZeroCopy | 0_Introduction | A | runtime, mapped-host, host-register | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| systemWideAtomics | 0_Introduction | B: upstream builds it on Linux x86_64 only (pageable memory access, HMM) | managed, linux-only | out of scope | - | not run | - | - | not run |
| template | 0_Introduction | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| UnifiedMemoryStreams | 0_Introduction | B: OpenMP host runtime (not part of the toolchain) | openmp, cublas, managed | out of scope | - | not run | - | - | not run |
| vectorAdd | 0_Introduction | A | runtime | built | - | exit 1 (1 launch) | exit 0 and `Test PASSED` (it compares every element on the host and exits 1 on the first mismatch) | `bin/vectorAdd` | not run |
| vectorAdd_nvrtc | 0_Introduction | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| vectorAddDrv | 0_Introduction | B: driver API | driver-api | out of scope | - | not run | - | - | not run |
| vectorAddMMAP | 0_Introduction | B: driver API virtual memory management (cuMemCreate, cuMemMap) | driver-api | out of scope | - | not run | - | - | not run |
| deviceQuery | 1_Utilities | A | runtime, p2p | link error | missing: `cudaDriverGetVersion`, `cudaGetErrorName` | not run | - | - | not run |
| deviceQueryDrv | 1_Utilities | B: driver API | driver-api | out of scope | - | not run | - | - | not run |
| topologyQuery | 1_Utilities | A | runtime, p2p | link error | missing: `cudaDeviceGetP2PAttribute`, `cudaGetErrorName` | not run | - | - | not run |
| boxFilter | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| convolutionSeparable | 2_Concepts_and_Techniques | A | runtime, symbols | link error | missing: `cudaGetErrorName`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| convolutionTexture | 2_Concepts_and_Techniques | A | runtime, texture, symbols | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray`, `cudaMemcpyToArray`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| dct8x8 | 2_Concepts_and_Techniques | A | runtime, texture, pitched | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray`, `cudaMallocPitch`, `cudaMemcpy2D`, `cudaMemcpy2DToArray` | not run | - | - | not run |
| EGLStream_CUDA_CrossGPU | 2_Concepts_and_Techniques | B: EGL streams, driver API, two GPUs | egl, driver-api, multi-gpu | out of scope | - | not run | - | - | not run |
| EGLStream_CUDA_Interop | 2_Concepts_and_Techniques | B: EGL streams and the driver API | egl, driver-api | out of scope | - | not run | - | - | not run |
| eigenvalues | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| FunctionPointers | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| histogram | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| imageDenoising | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| inlinePTX | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| inlinePTX_nvrtc | 2_Concepts_and_Techniques | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| interval | 2_Concepts_and_Techniques | A | runtime, event-timing, func-attrs | link error | missing: `cudaDeviceSetLimit`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaFuncSetCacheConfig`, `cudaGetErrorName` | not run | - | - | not run |
| MC_EstimatePiInlineP | 2_Concepts_and_Techniques | A | runtime, curand-device | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| MC_EstimatePiInlineQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandGetDirectionVectors32) | curand | out of scope | - | not run | - | - | not run |
| MC_EstimatePiP | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | not run |
| MC_EstimatePiQ | 2_Concepts_and_Techniques | B: cuRAND host library (curandCreateGenerator) | curand | out of scope | - | not run | - | - | not run |
| MC_SingleAsianOptionP | 2_Concepts_and_Techniques | A | runtime, curand-device | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| particles | 2_Concepts_and_Techniques | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| radixSortThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| reduction | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| reductionMultiBlockCG | 2_Concepts_and_Techniques | A | runtime, coop-launch, occupancy | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| scalarProd | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| scan | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| segmentationTreeThrust | 2_Concepts_and_Techniques | A | runtime, thrust, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| shfl_scan | 2_Concepts_and_Techniques | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| sortingNetworks | 2_Concepts_and_Techniques | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| streamOrderedAllocation | 2_Concepts_and_Techniques | A | runtime, mempool, event-timing | link error | missing: `cudaDeviceGetDefaultMemPool`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaFreeAsync`, `cudaGetErrorName`, `cudaMallocAsync`, `cudaMemPoolSetAttribute` | not run | - | - | not run |
| streamOrderedAllocationIPC | 2_Concepts_and_Techniques | B: memory-pool IPC between forked processes (Linux only), driver API | ipc, multi-process, driver-api, mempool | out of scope | - | not run | - | - | not run |
| streamOrderedAllocationP2P | 2_Concepts_and_Techniques | B: two GPUs with peer access (upstream min_gpus 2) | multi-gpu, p2p, mempool | out of scope | - | not run | - | - | not run |
| threadFenceReduction | 2_Concepts_and_Techniques | A | runtime, symbols | link error | missing: `cudaGetErrorName`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| threadMigration | 2_Concepts_and_Techniques | B: driver API (contexts moved between threads) | driver-api | out of scope | - | not run | - | - | not run |
| bf16TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| binaryPartitionCG | 3_CUDA_Features | A | runtime, occupancy | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| bindlessTexture | 3_CUDA_Features | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| cdpAdvancedQuicksort | 3_CUDA_Features | A | runtime, cdp, thrust, event-timing | compile error | cdpAdvancedQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(263): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpAdvancedQuicksort/cdpAdvancedQuicksort.cu(275): error: k | not run | - | - | not run |
| cdpBezierTessellation | 3_CUDA_Features | A | runtime, cdp | compile error | BezierLineCDP.cu (device): /ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLineCDP.cu(105): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpBezierTessellation/BezierLine | not run | - | - | not run |
| cdpQuadtree | 3_CUDA_Features | A | runtime, cdp, thrust | compile error | cdpQuadtree.cu (device): /ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu(540): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpQuadtree/cdpQuadtree.cu". | not run | - | - | not run |
| cdpSimplePrint | 3_CUDA_Features | A | runtime, cdp, device-printf | compile error | cdpSimplePrint.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu(91): error: kernel launch from __device__ or __global__ functions requires separate compilation mode 1 error detected in the compilation of "/ggml/Samples/3_CUDA_Features/cdpSimplePrint/cdpSimplePrint.cu". | not run | - | - | not run |
| cdpSimpleQuicksort | 3_CUDA_Features | A | runtime, cdp | compile error | cdpSimpleQuicksort.cu (device): /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(115): error: kernel launch from __device__ or __global__ functions requires separate compilation mode /ggml/Samples/3_CUDA_Features/cdpSimpleQuicksort/cdpSimpleQuicksort.cu(123): error: kernel laun | not run | - | - | not run |
| cudaCompressibleMemory | 3_CUDA_Features | B: driver API (cuMemCreate with compression) | driver-api | out of scope | - | not run | - | - | not run |
| cudaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| dmmaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| globalToShmemAsyncCopy | 3_CUDA_Features | A | runtime, async-copy, event-timing | compile error | globalToShmemAsyncCopy.cu (host): Samples/3_CUDA_Features/globalToShmemAsyncCopy/globalToShmemAsyncCopy.cu:543:89: error: initialization is not supported for __shared__ variables 1 error generated when compiling for host. | not run | - | - | not run |
| graphConditionalNodes | 3_CUDA_Features | A | runtime, graphs, graph-conditional | link error | missing: `cudaDriverGetVersion`, `cudaGetErrorName`, `cudaGraphAddNode`, `cudaGraphConditionalHandleCreate`, `cudaGraphCreate`, `cudaStreamBeginCaptureToGraph`, `cudaStreamCreate`, `cudaStreamGetCaptureInfo`, `cudaStreamUpdateCaptureDependencies` | not run | - | - | not run |
| graphMemoryFootprint | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaDeviceGetGraphMemAttribute`, `cudaDeviceGraphMemTrim`, `cudaDriverGetVersion`, `cudaGetErrorName`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphCreate` | not run | - | - | not run |
| graphMemoryNodes | 3_CUDA_Features | A | runtime, graphs, mempool, managed | link error | missing: `cudaDriverGetVersion`, `cudaEventCreate`, `cudaFreeAsync`, `cudaGetErrorName`, `cudaGraphAddKernelNode`, `cudaGraphAddMemAllocNode`, `cudaGraphAddMemFreeNode`, `cudaGraphAddMemcpyNode1D`, `cudaGraphCreate`, `cudaMallocAsync` | not run | - | - | not run |
| immaTensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, func-attrs, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| jacobiCudaGraphs | 3_CUDA_Features | A | runtime, graphs | link error | missing: `cudaGetErrorName`, `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphCreate`, `cudaGraphExecKernelNodeSetParams` | not run | - | - | not run |
| memMapIPCDrv | 3_CUDA_Features | B: driver API memory-map IPC between processes | driver-api, ipc, multi-process | out of scope | - | not run | - | - | not run |
| newdelete | 3_CUDA_Features | A | runtime, device-heap | link error | missing: `cudaDeviceSetLimit`, `cudaGetErrorName` | not run | - | - | not run |
| ptxjit | 3_CUDA_Features | B: driver API (cuLinkCreate, PTX JIT) | driver-api | out of scope | - | not run | - | - | not run |
| simpleCudaGraphs | 3_CUDA_Features | A | runtime, graphs, host-callback | link error | missing: `cudaEventCreate`, `cudaGetErrorName`, `cudaGraphAddHostNode`, `cudaGraphAddKernelNode`, `cudaGraphAddMemcpyNode`, `cudaGraphAddMemsetNode`, `cudaGraphClone`, `cudaGraphCreate`, `cudaLaunchHostFunc`, `cudaStreamCreate` | not run | - | - | not run |
| StreamPriorities | 3_CUDA_Features | A | runtime, stream-priority, event-timing | link error | missing: `cudaDeviceGetStreamPriorityRange`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaStreamCreateWithPriority` | not run | - | - | not run |
| tf32TensorCoreGemm | 3_CUDA_Features | A | runtime, tensor-cores, async-copy, func-attrs, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| warpAggregatedAtomicsCG | 3_CUDA_Features | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| batchCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgemmBatched`, `cublasDgemm_v2`, `cublasSetMatrix`, `cudaGetErrorName`, `cudaStreamCreate` | not run | - | - | not run |
| boxFilterNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | not run |
| cannyEdgeDetectorNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | not run |
| conjugateGradient | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas | out of scope | - | not run | - | - | not run |
| conjugateGradientCudaGraphs | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas, graphs | out of scope | - | not run | - | - | not run |
| conjugateGradientMultiBlockCG | 4_CUDA_Libraries | A | runtime, coop-launch, managed, occupancy, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| conjugateGradientMultiDeviceCG | 4_CUDA_Libraries | B: two GPUs (upstream min_gpus 2) | multi-gpu, managed, coop-launch | out of scope | - | not run | - | - | not run |
| conjugateGradientPrecond | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas | out of scope | - | not run | - | - | not run |
| conjugateGradientUM | 4_CUDA_Libraries | B: cuSPARSE | cusparse, cublas, managed | out of scope | - | not run | - | - | not run |
| cudaNvSci | 4_CUDA_Libraries | B: NvSciBuf/NvSciSync | nvsci, driver-api | out of scope | - | not run | - | - | not run |
| cuSolverDn_LinearSolver | 4_CUDA_Libraries | B: cuSOLVER | cusolver, cublas | out of scope | - | not run | - | - | not run |
| cuSolverRf | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | not run |
| cuSolverSp_LinearSolver | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | not run |
| cuSolverSp_LowlevelCholesky | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | not run |
| cuSolverSp_LowlevelQR | 4_CUDA_Libraries | B: cuSOLVER and cuSPARSE | cusolver, cusparse | out of scope | - | not run | - | - | not run |
| FilterBorderControlNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | not run |
| freeImageInteropNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | not run |
| histEqualizationNPP | 4_CUDA_Libraries | B: NPP and FreeImage | npp, freeimage | out of scope | - | not run | - | - | not run |
| jitLto | 4_CUDA_Libraries | B: nvJitLink, NVRTC and the driver API | nvjitlink, nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| lineOfSight | 4_CUDA_Libraries | A | runtime, texture, thrust, pitched | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaFreeArray`, `cudaGetErrorName`, `cudaMallocArray`, `cudaMemcpy2DToArray` | not run | - | - | not run |
| matrixMulCUBLAS | 4_CUDA_Libraries | A | runtime, cublas, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| MersenneTwisterGP11213 | 4_CUDA_Libraries | B: cuRAND host library | curand | out of scope | - | not run | - | - | not run |
| nvJPEG | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | not run |
| nvJPEG_encoder | 4_CUDA_Libraries | B: nvJPEG | nvjpeg | out of scope | - | not run | - | - | not run |
| oceanFFT | 4_CUDA_Libraries | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | not run |
| randomFog | 4_CUDA_Libraries | B: cuRAND and OpenGL/GLUT | curand, opengl, glut | out of scope | - | not run | - | - | not run |
| simpleCUBLAS | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasGetVector`, `cublasSetVector`, `cudaGetErrorName` | not run | - | - | not run |
| simpleCUBLAS_LU | 4_CUDA_Libraries | A | runtime, cublas | link error | missing: `cublasDgetrfBatched`, `cudaGetErrorName` | not run | - | - | not run |
| simpleCUBLASXT | 4_CUDA_Libraries | A | runtime, cublas, cublasXt | link error | missing: `cublasXtCreate`, `cublasXtDestroy`, `cublasXtDeviceSelect`, `cublasXtSetBlockDim`, `cublasXtSgemm`, `cudaGetErrorName` | not run | - | - | not run |
| simpleCUFFT | 4_CUDA_Libraries | B: cuFFT | cufft | out of scope | - | not run | - | - | not run |
| simpleCUFFT_2d_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | not run |
| simpleCUFFT_callback | 4_CUDA_Libraries | B: cuFFT (static, with device callbacks) | cufft | out of scope | - | not run | - | - | not run |
| simpleCUFFT_MGPU | 4_CUDA_Libraries | B: cuFFT, two GPUs (upstream min_gpus 2) | cufft, multi-gpu | out of scope | - | not run | - | - | not run |
| watershedSegmentationNPP | 4_CUDA_Libraries | B: NPP | npp | out of scope | - | not run | - | - | not run |
| bicubicTexture | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| bilateralFilter | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| binomialOptions | 5_Domain_Specific | A | runtime, symbols | link error | missing: `cudaGetErrorName`, `cudaMemcpyFromSymbol`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| binomialOptions_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| BlackScholes | 5_Domain_Specific | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| BlackScholes_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| convolutionFFT2D | 5_Domain_Specific | B: cuFFT | cufft | out of scope | - | not run | - | - | not run |
| dwtHaar1D | 5_Domain_Specific | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| dxtc | 5_Domain_Specific | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| fastWalshTransform | 5_Domain_Specific | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| FDTD3d | 5_Domain_Specific | A | runtime, symbols, event-timing | link error | missing: `cudaGetErrorName`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| fluidsGL | 5_Domain_Specific | B: cuFFT and OpenGL/GLUT | cufft, opengl, glut | out of scope | - | not run | - | - | not run |
| HSOpticalFlow | 5_Domain_Specific | A | runtime, texture | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaGetErrorName` | not run | - | - | not run |
| Mandelbrot | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| marchingCubes | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| MonteCarloMultiGPU | 5_Domain_Specific | B: cuRAND host library (curandCreateGeneratorHost) | curand | out of scope | - | not run | - | - | not run |
| nbody | 5_Domain_Specific | B: OpenGL/GLUT window (also with -benchmark), OpenMP | opengl, glut, openmp | out of scope | - | not run | - | - | not run |
| NV12toBGRandResize | 5_Domain_Specific | A | runtime, managed, texture, pitched, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaDestroyTextureObject`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName`, `cudaMemcpy2D`, `cudaStreamCreate` | not run | - | - | not run |
| p2pBandwidthLatencyTest | 5_Domain_Specific | A | runtime, p2p, event-timing | link error | missing: `cudaDeviceDisablePeerAccess`, `cudaEventCreate`, `cudaEventElapsedTime` | not run | - | - | not run |
| postProcessGL | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| quasirandomGenerator | 5_Domain_Specific | A | runtime, symbols | link error | missing: `cudaGetErrorName`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| quasirandomGenerator_nvrtc | 5_Domain_Specific | B: NVRTC and the driver API | nvrtc, driver-api | out of scope | - | not run | - | - | not run |
| recursiveGaussian | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| simpleD3D11 | 5_Domain_Specific | B: Direct3D 11 (Windows) | d3d11, windows-only | out of scope | - | not run | - | - | not run |
| simpleD3D11Texture | 5_Domain_Specific | B: Direct3D 11 (Windows) | d3d11, windows-only | out of scope | - | not run | - | - | not run |
| simpleD3D12 | 5_Domain_Specific | B: Direct3D 12 (Windows) | d3d12, windows-only | out of scope | - | not run | - | - | not run |
| simpleGL | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| simpleVulkan | 5_Domain_Specific | B: Vulkan window | vulkan, glfw | out of scope | - | not run | - | - | not run |
| simpleVulkanMMAP | 5_Domain_Specific | B: Vulkan window, driver API | vulkan, glfw, driver-api, curand | out of scope | - | not run | - | - | not run |
| smokeParticles | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| SobelFilter | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| SobolQRNG | 5_Domain_Specific | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| stereoDisparity | 5_Domain_Specific | A | runtime, texture, event-timing | link error | missing: `cudaCreateChannelDesc`, `cudaCreateTextureObject`, `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| volumeFiltering | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| volumeRender | 5_Domain_Specific | B: OpenGL/GLUT window | opengl, glut | out of scope | - | not run | - | - | not run |
| vulkanImageCUDA | 5_Domain_Specific | B: Vulkan window | vulkan, glfw, driver-api | out of scope | - | not run | - | - | not run |
| alignedTypes | 6_Performance | A | runtime | link error | missing: `cudaGetErrorName` | not run | - | - | not run |
| cudaGraphsPerfScaling | 6_Performance | A | runtime, graphs, event-timing | link error | missing: `cudaEventElapsedTime`, `cudaGraphInstantiateWithFlags`, `cudaGraphUpload`, `cudaStreamCreate` | not run | - | - | not run |
| LargeKernelParameter | 6_Performance | A | runtime, symbols | link error | missing: `cudaGetErrorName`, `cudaMemcpyToSymbol` | not run | - | - | not run |
| transpose | 6_Performance | A | runtime, event-timing | link error | missing: `cudaEventCreate`, `cudaEventElapsedTime`, `cudaGetErrorName` | not run | - | - | not run |
| UnifiedMemoryPerf | 6_Performance | A | runtime, managed, mapped-host | link error | missing: `cudaGetErrorName`, `cudaMemPrefetchAsync`, `cudaStreamAttachMemAsync`, `cudaStreamCreate` | not run | - | - | not run |
| cuda-c-linking | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api | out of scope | - | not run | - | - | not run |
| device-side-launch | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api, cdp | out of scope | - | not run | - | - | not run |
| ptxgen | 7_libNVVM | B: libNVVM | nvvm | out of scope | - | not run | - | - | not run |
| simple | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api | out of scope | - | not run | - | - | not run |
| uvmlite | 7_libNVVM | B: libNVVM and the driver API | nvvm, driver-api, managed | out of scope | - | not run | - | - | not run |
| cudaNvSciBufMultiplanar | 8_Platform_Specific/Tegra | B: Tegra: NvSciBuf | tegra, nvsci, driver-api | out of scope | - | not run | - | - | not run |
| cudaNvSciNvMedia | 8_Platform_Specific/Tegra | B: Tegra: NvSci and NvMedia | tegra, nvsci, nvmedia, driver-api | out of scope | - | not run | - | - | not run |
| cuDLAErrorReporting | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | not run |
| cuDLAHybridMode | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | not run |
| cuDLALayerwiseStatsHybrid | 8_Platform_Specific/Tegra | B: Tegra: cuDLA | tegra, cudla | out of scope | - | not run | - | - | not run |
| cuDLALayerwiseStatsStandalone | 8_Platform_Specific/Tegra | B: Tegra: cuDLA and NvSci | tegra, cudla, nvsci | out of scope | - | not run | - | - | not run |
| cuDLAStandaloneMode | 8_Platform_Specific/Tegra | B: Tegra: cuDLA and NvSci | tegra, cudla, nvsci | out of scope | - | not run | - | - | not run |
| EGLSync_CUDAEvent_Interop | 8_Platform_Specific/Tegra | B: Tegra: EGL sync, OpenGL ES, X11 | tegra, egl, opengl, x11, driver-api | out of scope | - | not run | - | - | not run |
| fluidsGLES | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES, cuFFT | tegra, cufft, gles, egl, x11 | out of scope | - | not run | - | - | not run |
| nbody_opengles | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES | tegra, gles, egl, x11, openmp | out of scope | - | not run | - | - | not run |
| simpleGLES | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES | tegra, gles, egl, x11 | out of scope | - | not run | - | - | not run |
| simpleGLES_EGLOutput | 8_Platform_Specific/Tegra | B: Tegra: OpenGL ES over EGLOutput | tegra, gles, egl | out of scope | - | not run | - | - | not run |
