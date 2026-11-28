# Module E: the CUDA runtime and cuBLAS shims

`libicudart.a` and `libicublas.a` let llama.cpp's ggml-cuda, compiled by clang, run on libicuda (`libicuda/include/tinynv.h`).
They are ported from macuda's `cuda-shim/libtinycudart` and `cuda-shim/libtinycublas` (macuda @ 4dfe821), following the
audit `docs/audit/E-F-shim-build.md`. Each source file names its origin and its audit row in its first lines.

| Path | What | Audit row |
|---|---|---|
| `cudart/cudart.c` | init, errors, allocations, kernel registration, the classic launch ABI | rewrite (H1, H4, M2, M3, M9, M11, L2, L5, L9, L10) |
| `cudart/cudart_api.c` | streams, events, copies, device queries, launches with attributes | fix (H2, H3, M3, M4, M12, L1, L3, L4, L6, L7, L11, L15) |
| `cudart/graph.c` | stream capture and graphs | fix (M5, L4) |
| `cudart/fatbin.c` | fatbin and cubin parsing | rewrite (M1) |
| `cudart/hostpool.c`, `hostpool.h` | pinned host memory pool | fix (M8, L8) |
| `cudart/demangle.cpp` | LLVM's demangler, for kernel-name matching | keep |
| `cublas/cublas.c` | cuBLAS and cuBLASLt | fix (H2, H5, M6, M7 guard, M10, L12, L13) |
| `cublas/gemm.cu`, `kernels/*.cu` | device code built locally in the pinned image and checked against `toolchain/cubins.manifest` | keep (gemm.cu: M7 one-line fix) |
| `include/icudart_compat.h` | the classic launch ABI declarations for C++ host code | keep |
| `shim.mk` | build and test rules, included by the top Makefile | fix (M14, M15, M16 partly) |

## Build and test

- `make` builds `build/libicudart.a` and `build/libicublas.a` (the names `toolchain/link-llama.sh` reads), and the tests.
  `SHIM_ARCH=sm_86|sm_120|multi` picks the embedded cubins (default sm_120).
- `make test` runs `test-shim`: `test/makefile-guard.sh`, `findings` (one or more cases per finding, on the recording driver
  `test/mock_tinynv.c`), `threads`, `sample_apis` (the entry points added for NVIDIA's cuda-samples, each case failing
  against a body that only returns success), macuda's ported tests on libicuda's null device (`ICUDA_NULL_DEVICE=1`),
  and `tools/coverage.sh --check`.
- `make test-asan` runs the same with ASan and UBSan; `make test-tsan` runs `threads` under ThreadSanitizer.
- `make fuzz-e` runs `test/fuzz_e.c` (ASan + UBSan, fixed seed): GEMM arguments against a cuBLAS-contract oracle, and
  mutated fatbins through the parser. `FUZZ_E_ITERS=n` changes the count (default 20000 of each).
- `make analyze` includes `analyze-shim` (clang's static analyzer over the shim's C files).
- `make test-shim-red MACUDA=/path/to/macuda` builds `findings` from the macuda commit pinned in
  `toolchain/pins.env` and checks that every case marked RED fails and every case marked GREEN passes.
  This optional baseline runs separately from `make test`.

Every test runs under `env -u TINYNV_SOCKET -u TINYNV_PCI` and refuses to start if either is set: none of them touches a card.

## Findings

Fixed means changed in the source and covered by a case that fails on macuda and passes here (`make test-shim-red`),
unless noted.

| Finding | Status | Tests |
|---|---|---|
| H1 last error per thread, sticky errors | fixed | `h1_*`, `threads` |
| H2 stream handles in cuBLAS and the runtime | fixed | `h2_*`, `threads` |
| H3 copy direction from ownership; invalid kinds | fixed | `h3_*` |
| H4 classic-ABI state per thread; init once | fixed | `h4_*`, `threads` (TSan) |
| H5 GEMM argument validation (`CUBLAS_STATUS_INVALID_VALUE`) | fixed | `h5_*`, `fuzz_e` |
| H6 CUDA image pinned by a mutable tag | **deferred**: module F (build/container); the shim never pulls an image | - |
| M1 bounded fatbin/cubin parsing | fixed | `m1_*`, `fuzz_e`, `test_pick_image` |
| M2 `cudaSetupArgument` bounds and size | fixed | `m2_*` |
| M3 error codes | fixed | `m3_*` |
| M4 launch attributes | fixed | `m4_*` |
| M5 capture per stream, modes, recorded copies, node introspection, recording ended | fixed (introspection returns the real nodes rather than NotSupported) | `m5_*`, `link_smoke` |
| M6 TF32 only on request | fixed | `m6_*`, `batched_capture` |
| M7 scalar GEMM `int` index | fixed: `gemm.cu` and the cubins rebuilt from it (`toolchain/cubins.manifest`; only `tinyblas_gemm_f32` and `tinyblas_gemm_f32_ptrs` changed code); the host guard is removed. The device side has no offline test | `m7_scalar_large` (GREEN: the GEMM now reaches the scalar kernel) |
| M8 host pool size overflow | fixed | `m8_hostpool`, `link_smoke` |
| M9 NULL and pre-init dereferences | fixed | `m9_*` |
| M10 lazy globals in cuBLAS | fixed | `m10_cublas_threads`, `threads` |
| M11 null device only on request | fixed (`ICUDA_NULL_DEVICE=1`) | `m11_*` |
| M12 capabilities not provided report 0 | fixed | `m12_attrs` |
| M13 `tinycc` temp files | **deferred**: module F; `tinycc` is not imported | - |
| M14 unpinned host LLVM | **deferred**: module F; `shim.mk` takes LLVM from one place (`ICUDA_LLVM_PREFIX`) and names it when missing | - |
| M15 cubins without an in-tree rebuild | fixed: build locally with `toolchain/build-cubins.sh --install`; `shim.mk` embeds the outputs after `toolchain/verify-cubins.sh` checks their hashes | `make test-toolchain` |
| M16 not relocatable, home path in the release | **deferred**: module F; the shim objects are built with `-ffile-prefix-map` | - |
| M17 `setup.sh cuda` false success | **deferred**: module F; `setup.sh` is not part of the shim | - |
| M18 `install.sh` unverified unzip | **deferred**: module F | - |
| L1 per-card props; props and attributes agree | fixed (arch table 86/89/120; errors propagate) | `m12_attrs` |
| L2 `cudaSetDevice` ordinal, `cudaGetDeviceCount` with no device | fixed | `l2_set_device`, `m9_init_fail` |
| L3 `cudaEventDestroy` | fixed | `l3_event_destroy` |
| L4 stream/event flags; event record and wait in a capture | fixed | `l4_flags`, `m5_*` |
| L5 error strings | fixed | `l5_error_strings` |
| L6 occupancy | fixed | `l6_occupancy` |
| L7 `cudaDeviceGetPCIBusId` length | fixed | `l7_pcibus` |
| L8 unchecked allocations | fixed (by reading; no allocation-failure injection) | - |
| L9 unregister, long names, overload collisions | fixed | `l9_unregister` |
| L10 InvalidDeviceFunction, InvalidMemcpyDirection | fixed | `m3_unresolved_kernel`, `h3_invalid_kind` |
| L11 2D copy extents | fixed | `l11_2d_overflow` |
| L12 split-K counters after a failed split | fixed | `l12_splitk_reset` |
| L13 `cublasCreate` leak and NOT_INITIALIZED | fixed | `m9_init_fail` |
| L14 internal symbols exported | fixed (hidden visibility) | `tools/coverage.sh --check` |
| L15 `cudaFuncGetAttributes` sizes | fixed | `l15_func_attrs` |
| L16-L23 build scripts | **deferred** or not imported: module F | - |
| Verifier, 91947b5: a missing `shim.mk` let `make all` succeed without the archives | fixed: `all` depends on both archives; `shim.mk` is a hard include for every goal but `clean` | `test/makefile-guard.sh` |
| Verifier: an unsupported GemmEx type was refused silently | fixed: logged once | `gemm_types_logged` |
| Verifier: cuBLASLt attribute sets accepted anything | fixed: a defined attribute and its type's size, else INVALID_VALUE; not stored | `lt_attributes` |
| Verifier: GemmEx accepted combinations cuBLAS rejects | fixed: cuBLAS's table, `gemm-types.md` | `gemm_types_table` |

Unsupported entry points fail with `cudaErrorNotSupported` / `CUBLAS_STATUS_NOT_SUPPORTED` and log once each
(`stubs_fail_loud`). `cudaDeviceSetLimit` is the exception: it refuses every limit with `cudaErrorUnsupportedLimit`, the
code its header gives for a limit the device does not support, logged once per limit (`sample_apis`
`limits_are_refused`). The status of every exported entry point is in `api-coverage.md`, generated from `api-status`.

## Changes to macuda's tests, on purpose

- `link_smoke.c`: hostpool calls renamed; `cudaHostUnregister` reports `cudaErrorHostMemoryNotRegistered`; the capture
  runs on a created stream (the legacy stream is not capturable, as in CUDA); `cudaGraphGetNodes` reports the graph's
  two nodes (a memset and a copy) and the kernel-attribute query refuses the memset node.
- `splitk_dispatch.c`, `splitk_check.sh`: `icublas_` names; `env -u` for the socket; under a capture the split counters'
  zeroing is recorded too, so the ON arm's capture holds 1 fill and replays 3 nodes.
- `batched_capture.c`: `icudart_`/`icublas_` names; sets `CUBLAS_TF32_TENSOR_OP_MATH`, as ggml does (M6).
- `test_pick_image.c`: `icudart_` names; links the archive instead of including `fatbin.c`.

## Driver API from libicuda (asked for here, provided in `libicuda/include/tinynv.h`)

| Request | libicuda | The shim now | Tests (red on c9bf8b1 / macuda, green here) |
|---|---|---|---|
| `tinynv_ptr_kind(dev, p, n)` | DEVICE / HOST / BAD from the driver's own allocation table, by the size asked for; the null device records its allocations too, and `tinynv_free` refuses a pointer that is not one | `icudart_ptr_kind` asks the driver; the runtime's own registry is gone | `test_shim_api ptr_kind` (new symbol); the shim's H3/H5 cases on the recording driver |
| A NULL stream refused on hardware | every call taking a stream returns `TINYNV_ERR_INVALID`, named, with nothing written, when the device is a card; `stream_needs_wait(NULL)` answers 1; the null device keeps NULL as "host" | nothing to switch: it never passes NULL, and now could not do so silently | `test_shim_api null_stream`: 10 of 15 checks fail on c9bf8b1's driver |
| The lost-device latch | `tinynv_device_lost(dev)`: NONE / TRANSPORT / CARD / WINDOW, no bus operation; before a boot, the session's own latch | `icudart_status` maps any failure on a lost device to the sticky `cudaErrorLaunchFailure`, not only an exec's | `test_shim_api lost`; findings `drv_lost_sticky` (RED on macuda's shim) |
| `tinynv_sm_fits` and a kernel-name list | `tinynv_sm_fits` is public (the inline rule is `tinynv_arch_sm_fits`); `tinynv_module_kernel_count` / `_name` list what the driver's cubin reader found | `fatbin.c` uses `tinynv_sm_fits`; registration takes the names from the module; the shim's own section-table reader (`icudart_cubin_kernels`) is gone, and `shim.mk` no longer reaches into `libicuda/src/drv` | `test_shim_api sm_fits`; findings L9/M3 cases on the recording driver (which now lists names as the driver does) |
| The null device's `tinynv_launch` race | its launch count and its line under `g_lock`, and `event_record` reads the count under it | - | `test_null_threads` under TSan (`make test-tsan`): a data race at `tinynv_launch` on c9bf8b1 |
