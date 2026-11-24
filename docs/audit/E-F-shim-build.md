# Audit E + F: CUDA compatibility layer, build and link

Source: macuda at `4dfe821de82b44ce68d2f2ed9955bc80cf8965e5` (HEAD on 2026-11-20). The import plan names 523fe40.
`git diff --stat 523fe40 4dfe821` over everything in scope prints nothing, so this audit applies to both commits.

Scope:
- **E**:
  - `cuda-shim/libtinycudart/` (cudart.c, cudart_api.c, graph.c, fatbin.c, hostpool.c/.h, demangle.cpp, the copy and keepalive kernels, tinynv_stub.c, build.sh)
  - `cuda-shim/libtinycublas/` (cublas.c, gemm.cu)
  - `cuda-shim/include/tinynv.h`
- **F**:
  - `cuda-shim/build/*` and `cuda-shim/Makefile`
  - the build and link parts of `setup.sh`
  - `install.sh`
  - `tools/pick-bin.sh`
  - `libtinynv/tools/fetch_firmware.sh` and `fetch_nv_headers.sh`, as far as setup.sh calls them

Paths below are relative to the macuda root unless they start with `cuda-shim/`.

## What was run (evidence)

Mostly reading. Nothing touched the card, the real `${TMPDIR}tinygpu.sock`, the network, a container runtime, `setup.sh`, `install.sh` or `pick-bin.sh` (pick-bin.sh calls setup.sh).

- **TinyGPU server pid.** `pgrep -f "TinyGPU server"` printed 57296 before the work, before and after every probe run, and at the end.
- **Scratch build.**
  - `cuda-shim/` (sources only) was copied to the session scratchpad. `make -s BUILD=build/shim all` ran there with `TMPDIR` pointed at the scratchpad.
  - Result: rc 0 and 0 warnings in make.log under the Makefile's shim flags (`-Wall -Wextra -Wno-unused-parameter`, `cuda-shim/Makefile:23`). The Makefile does not pass `-Werror` to the shim libraries.
  - The `build/shim` archives in the macuda tree were not used. They are older than the latest libtinynv commits.
- **Probes.**
  - A probe program (scratchpad `probe/probe_ef.c`, in neither repo) was linked against the scratch archives.
  - It ran on libtinynv's null device. The run unset `TINYNV_SOCKET` and `TINYNV_PCI` and pointed `TINYGPU_APP` and `TINYGPU_SERVER_SCRIPT` at nonexistent paths, so no server could start. Each run had a 20 s or 60 s alarm.
  - Every result tagged *(probe)* below comes from this run.
- **Sanitizers.**
  - The six shim `.c` files, the probe and the four shim test programs (link_smoke, cublas_contract, splitk_dispatch, batched_capture) were rebuilt with `-fsanitize=address,undefined -fno-sanitize-recover=undefined`.
  - They were linked against the scratch `libtinynv.a`, the embedded-cubin objects and `demangle.o`.
  - The four shipped tests report 0 sanitizer findings and pass.
  - Probe sanitizer findings: UBSan out-of-bounds at `cudart.c:242`, and ASan SEGV at `tinynv.c:776` and `tinynv.c:1400` (details at each finding).
- **No fetches.** After the scratch build, `third_party/` holds only what was copied in (no new tarball, no `.part` file). make.log has no `curl`, `fetch`, `docker` or `container` line.
- **Shell semantics.** An eight-line `sh` script reproduced the `set -e` behaviour behind M17.
- **Entry points.** `nm` on the scratch `libtinycudart.a` and `libtinycublas.a` shows 88 exported CUDA or cuBLAS symbols (63 cudart including `__cuda*`, 25 cuBLAS and cuBLASLt). It also shows 39 exported internal `tinycudart_*` / `tinycublas_*` symbols.
- **Built binaries.**
  - `otool -L cuda-shim/build/bin-sm_86/llama-server-null` shows `/opt/homebrew/opt/openssl@4/lib/libssl.4.dylib` and `libcrypto.4.dylib` by absolute path.
  - `strings` on `libtinycudart.a` shows 16 `/Users/...` paths.
- **Not run:**
  - `make test`: it runs the libtinynv suite and has a container rule.
  - `tools/test-offline-compat.sh`, any cubin rebuild, and any docker or container command.

## Counts

| Severity | Count |
|---|---|
| Critical | 0 |
| High | 6 |
| Medium | 18 |
| Low | 23 |

**Ranking rule** (same as the A-B audit): severity is the consequence plus whether ordinary use reaches it.

- **Critical:** can panic the Mac or corrupt the card on an ordinary trigger.
- **High:** a critical-class or memory-corruption consequence on a narrow trigger, or a silent wrong result on an ordinary trigger. Must be fixed before import.
- **Medium:** fix during import.
- **Low:** fix when the code is touched.

Each finding is labelled with one of two kinds of reachability:
- **ggml today**: llama.cpp or stable-diffusion.cpp on the current code path.
- **other CUDA program**: a conformant program that iCuda's public surface invites.

No critical: nothing in E or F that ggml reaches today can panic the Mac or corrupt the card on an ordinary trigger. Every route by which E can make the GPU read or write a wrong address (H3, H4, H5, M7) needs either a non-ggml caller or concurrency that ggml does not use today.

Whether a stray GPU access inside the card's own VA space can take down the host belongs to module D's fault path, not to this audit. If it can, H3, H4, H5 and M7 move up one level (see "Needs a human security review").

## Critical

None.

## High

### H1. `cudaGetLastError` loses errors: every success overwrites the last error, and the state is one global

**Where:**
- `cuda-shim/libtinycudart/cudart.c:72`: `static cudaError_t g_lasterr`, commented "real impl = thread-local".
- The `return g_lasterr = ...` pattern throughout cudart.c, for example `:259`.
- `cuda-shim/libtinycudart/cudart_api.c:52-57`: `S()` and `E()` assign on success too.

**What happens:**
- In CUDA, a successful call does not clear the last error, and the error state is per thread.
- Here, every successful call sets `g_lasterr = cudaSuccess`.
- ggml launches through the classic ABI. The clang stub ignores `cudaLaunch`'s return value. ggml then checks once per graph node (`llama.cpp/ggml/src/ggml-cuda/ggml-cuda.cu:3080`), after possibly several launches and async copies.
- So a refused launch followed by a good launch or memset in the same node is reported as success, and the node's output is whatever was in memory. Refusal causes include an unresolved kernel, the thread or register limit, the shared-memory carveout, and the params length.
- With several threads, thread B's success also clears thread A's error.

**Evidence:** *(probe)* `lasterr`: `cudaLaunchKernelExC` returns 98, then `cudaMemsetAsync` returns 0, then `cudaGetLastError()` returns 0. CUDA would return 98. Sanitizers are clean on this path.

**Reach:** ggml today, whenever any launch is refused.

**Decision: rewrite the error state.**
- Use `_Thread_local` storage.
- Set it only on failure; `cudaGetLastError` reads and clears it, `cudaPeekAtLastError` reads it.
- Add a separate sticky "context lost" latch for driver-fatal errors, fed by libtinynv's lost-GPU latch, so that once the card is gone every call fails.

### H2. `cublasSetStream_v2` stores the raw handle: 0, `cudaStreamLegacy` and `cudaStreamPerThread` are not mapped

**Where:** `cuda-shim/libtinycublas/cublas.c:261`: `((struct tinyblas_handle*)h)->stream=(tinynv_stream_t)s;`.

**What happens:**
- Stream 0 (the most common `cublasSetStream` argument outside ggml) stores NULL.
- libtinynv treats a NULL stream as "not on GPU" (`tinynv.c:801`: `ON_GPU(s) ((s) && (s)->dev->has_pci)`). Its copy and memset fall back to a host `memcpy` or `memset` on the raw device address (`tinynv.c:823, :982, :1057`). On a real card that means:
  - The split-K workspace setup does `tinynv_memset(h->stream, h->cnt, 0, 64 KiB)` (`cublas.c:109`). That is a host `memset` of 64 KiB at a GPU VA (around 0x10_0000_0000+). It either faults or overwrites whatever host mapping is there.
  - The eager batched path reads pointer arrays with `tinynv_memcpy_dtoh(s, ...)` (`cublas.c:347`, `:386`), which becomes a host `memcpy` from a GPU VA.
  - The GEMM launch itself is refused (status 13).
- `cudaStreamLegacy` (1) and `cudaStreamPerThread` (2) are dereferenced as pointers. The process segfaults.

**Evidence:** *(probe, null device, so no host corruption)*
- `gemm_nullstream`: `cublasSgemm` returns 13 (EXECUTION_FAILED); cuBLAS returns 0.
- `gemm_perthread`: ASan SEGV at address 0x2 in `tinynv_launch` (`tinynv.c:1400`).
- The memset and dtoh host fallbacks are from reading `tinynv.c:801-1057`. They were not exercised against a card.

**Reach:** not ggml today; ggml binds each handle to a created stream (`common.cuh:1438`). Any other cuBLAS program reaches it on its first `cublasSetStream(h, 0)`.

**Decision: fix.**
- Map 0, 1 and 2 to the runtime default stream, as `cudaConfigureCall` does (`cudart.c:238`).
- Validate the handle.
- Make libtinynv refuse a NULL stream on a device that has a card, instead of falling back to host memory (module B/D contract).

### H3. Memcpy direction: `cudaMemcpyDefault` and invalid kinds become host copies or host-as-device copies

**Where:**
- `cuda-shim/libtinycudart/cudart.c:266-274`: synchronous `cudaMemcpy`. Kinds 1, 2 and 3 go to the driver. Every other value, including `cudaMemcpyDefault` (4) and garbage, does `memcpy(dst,src,n)` on the host. The `tinynv_stream_sync` result at `:274` is dropped.
- `cuda-shim/libtinycudart/cudart_api.c:134`, `:207`: async and 2D `cudaMemcpyDefault`. A pointer counts as host only if it came from the pinned pool. Any other host pointer, such as `malloc` memory or the stack, is classified device-to-device, so the copy kernel runs with a host address as a GPU VA.
- `cuda-shim/libtinycudart/cudart_api.c:281-284`: `cudaDevAttrUnifiedAddressing` is advertised as 1, which tells programs that `cudaMemcpyDefault` is safe to use.

**What happens:**
- Synchronous `cudaMemcpy(..., cudaMemcpyDefault)` with a device pointer on either side does a host `memcpy` on a GPU VA. Result: host segfault or host corruption.
- Async Default from pageable memory makes the GPU read or write at a host address. That address is either unmapped in the GPU (MMU fault) or aliases a different device allocation (silent corruption of another buffer).

**Evidence:** reading. ggml never passes `cudaMemcpyDefault` (checked by grep), and the shim's `cudaMemcpyPeerAsync` passes `cudaMemcpyDeviceToDevice` (`cudart_api.c:162`), so ggml does not reach the classifier. The probe did not exercise this, because on the null device device pointers are host pointers and the bug cannot show.

**Reach:** other CUDA programs. Default is idiomatic once UVA is advertised.

**Decision: rewrite pointer classification.**
- Classify a pointer as device only if it lies inside libtinynv's VA window and an allocation. libtinynv knows the tlsf range [0x10_0000_0000, 2^44); add a `tinynv_ptr_kind()` query.
- Classify it as host if it is in the pinned pool.
- Treat anything else as pageable host memory, staged through the pinned pool.
- Refuse unknown kinds with `cudaErrorInvalidMemcpyDirection`.
- Make the synchronous `cudaMemcpy` share one implementation with the async path, and propagate the sync result.

### H4. Classic-ABI launch state is process-global and unlocked

**Where:**
- `cuda-shim/libtinycudart/cudart.c:70-71`: `g_grid, g_block, g_shmem, g_stream, g_params[4096], g_params_len`.
- `:237-260`: `cudaConfigureCall` / `cudaSetupArgument` / `cudaLaunch`.
- `:54-81`: `ensure_init`. Its `if (g_init) return; g_init=1;` lets a second thread see `g_dev` / `g_default_stream` still NULL.

**What happens:**
- Two threads issuing `<<<>>>` at once interleave their configure, setup and launch sequences.
- Thread A's kernel can launch with thread B's grid and, worse, B's parameter block. The GPU then writes through B's pointers with A's kernel.
- The init race passes a NULL device or stream into the driver (see M9).

**Evidence:** reading. Not probed: a race needs a card to show its consequence.

**Reach:** any multi-threaded host. That includes stable-diffusion.cpp or llama.cpp configured with several CUDA contexts, and every program that launches from worker threads. ggml's usual single compute thread does not reach it.

**Decision: rewrite.**
- Make the launch state `_Thread_local`. CUDA's configure-call stack is per thread.
- Initialise with `pthread_once`.

### H5. GEMM arguments are not validated

**Where:**
- `cuda-shim/libtinycublas/cublas.c:149-227` (`launch_gemm_tc`) and `:229-253` (`launch_gemm`).
- The public wrappers at `:263-293` and `:300-363`.

**What happens:**
- No check that `m, n, k >= 0`, `lda >= max(1, rows(op(A)))` (and likewise for `ldb` and `ldc`), `batch >= 0`, or that the strides are consistent.
- Every `op` other than `CUBLAS_OP_N` is treated as `T`, so an invalid value or `CUBLAS_OP_C` on real data runs silently.
- A negative `m` becomes a grid of `(unsigned)((m+63)/64)`. Negative leading dimensions make every tile offset point below the buffer. The kernel then reads and writes outside the matrices.

**Evidence:** *(probe)* `gemm_neg`: `cublasSgemm(m=-128, lda=-5, ldc=-7)` returns 0. The driver reports `would launch tinyblas_gemm_f32_tc grid=(4294967295,1,1)`. cuBLAS returns 7 (INVALID_VALUE).

**Reach:** other CUDA programs, or a ggml bug. ggml's own shapes are valid.

**Decision: fix.**
- Add one `gemm_check()` that applies cuBLAS's INVALID_VALUE rules (m/n/k/batch ≥ 0, ld ≥ max(1, rows), op ∈ {N, T, C}; C is the same as T for real types).
- Return early with success on `m==0 || n==0`.
- Run it before any workspace or launch work.
- Add 64-bit overflow checks on `ld*cols` and `stride*batch` against the allocation.

### H6. The CUDA image that produces device code and host headers is pinned by a mutable tag

**Where:**
- `cuda-shim/build/tinycc:20`
- `cuda-shim/build/fetch-cuda-headers.sh:26`
- `install.sh:25` and `:174` (`image pull`)
- `cuda-shim/build/spike-cubin.sh:15`

All use `nvidia/cuda:13.0.3-devel-ubuntu24.04`.

**What happens:**
- The tag can be re-pushed. That container's `nvcc` writes every fatbin embedded in the binaries. Its headers are copied into `cuda-shim/cuda-13` and become part of the host compile.
- A changed image changes shipped GPU code with no diff in the repo.
- The run is implicit (`docker run` pulls an absent image), so even a machine without `install.sh` fetches whatever the tag points at today.

**Evidence:** reading.

**Reach:** every build.

**Decision: fix.**
- Pin by `@sha256:` digest in one place, sourced by all four scripts.
- Pass `--pull=never` for runs.
- Record the digest in the build-id string.

## Medium

1. **M1. `fatbin.c` parses unbounded input** (`cuda-shim/libtinycudart/fatbin.c:58-71`, `:79-96`). *(reading)*
   - The fallback scan walks 8 MiB from `data` with no length.
   - It computes `*out_len = shoff + shentsize*shnum` with nothing bounding it (`:65`).
   - `tinycudart_cubin_kernels` does not check `shstrndx < shnum` or `shentsize`. Its `e + shoff + shstrndx*shentsize + 24` (`:85`) and the name offsets are not checked against `len` before `strncmp`/`strdup`.
   - A NULL `fatCubin` crashes.
   - The input is the program's own embedded fatbin, so this is a robustness problem, not a trust-boundary one. But iCuda will load arbitrary programs, and import-plan requires fuzzing for every parser of outside data.
   - **Rewrite** on top of libtinynv's bounded ELF reader, and add a libFuzzer target.
2. **M2. `cudaSetupArgument` silently drops arguments and has a wrapping bound** (`cuda-shim/libtinycudart/cudart.c:241-244`).
   - An argument past 4096 bytes returns success and is dropped *(probe `setuparg`: returns 0)*.
   - `offset+size` wraps, so `offset = SIZE_MAX-3` passes the bound and `memcpy` writes far outside `g_params` *(probe `setuparg_wrap`: UBSan "index 18446744073709551612 out of bounds for type 'unsigned char[4096]'" at `cudart.c:242`)*.
   - Clang's stubs pass sane offsets, but CUDA 12.1+ kernels may take up to 32 KiB of parameters.
   - **Fix:** use `size <= cap && offset <= cap - size`, return `cudaErrorInvalidValue` past it, and size the buffer to the CUDA limit.
3. **M3. Error codes collapse.** *(reading)*
   - Every driver failure becomes `cudaErrorUnknown` (999) (`cudart.c:120`, `cudart_api.c:52-57`).
   - OOM from `cudaMalloc` is not `cudaErrorMemoryAllocation` (`cudart.c:261-263`).
   - The synchronous `cudaMemcpy` drops its sync result (`cudart.c:274`).
   - Programs that retry or free on `cudaErrorMemoryAllocation` instead see a generic failure.
   - **Fix** with one status-to-error table shared by both files.
4. **M4. Launch attributes are dropped.** *(reading)*
   - `cudaLaunchKernelExC` ignores `attrs` (cluster dimensions, cooperative) (`cudart_api.c:367-370`).
   - `cudaFuncSetAttribute` returns success for cluster attributes, for function entries past 4096, and for negative values (`:311-321`).
   - `launch_args` only warns when dynamic shared memory is over the limit, then truncates it with `(unsigned)dyn` (`:347-366`).
   - A program that needs a cluster or cooperative launch gets a non-cooperative launch, with wrong results or a deadlocked grid sync.
   - **Fix:** refuse any attribute that is not honoured (`cudaErrorNotSupported`), and refuse oversized `dyn`.
5. **M5. Capture semantics are partial.** *(reading)*
   - There is one global capture, not one per stream or per thread (`graph.c:52`).
   - `cudaStreamCaptureMode` is ignored, so unsafe calls are not refused in Global or ThreadLocal mode.
   - Synchronous `cudaMemcpy` / `cudaMemset` and `cudaMemcpyPeerAsync` during a capture are only noted (`graph.c:59-65`, `cudart_api.c:162`, `:213`). They run eagerly, and the replay misses them.
   - `cudaGraphGetNodes` reports 0 nodes with success (`graph.c:309-322`). ggml only uses it to look for clusters, but another caller is told an empty graph.
   - A replay that fails halfway while driver recording is active returns without `tinynv_graph_end` (`graph.c:261-276`), which leaves libtinynv recording. This needs `TINYNV_GRAPH_RESIDENT=1`, which is off by default (`exec.c:2798`).
   - **Fix:**
     - Keep capture state per stream.
     - Refuse what CUDA refuses, by mode.
     - End or abort the recording on every exit path.
     - Return `cudaErrorNotSupported` from node introspection rather than an empty list.
6. **M6. f32 GEMM always runs as TF32** (`cuda-shim/libtinycublas/cublas.c:210`, `:262`; `math_mode` is stored and never read). *(reading)*
   - `CUBLAS_COMPUTE_32F`, `_PEDANTIC` and `CUBLAS_DEFAULT_MATH` all get 10-bit-mantissa products.
   - That matches what ggml asks for, and silently loses precision for everyone else.
   - **Fix:** honour the compute type and math mode. Use the scalar f32 kernel for pedantic or default math, or refuse.
7. **M7. The scalar GEMM kernel truncates its index to `int`** (`cuda-shim/libtinycublas/gemm.cu:18-19`: `int ai = ... (long)e*lda ...`). *(reading)*
   - Above 2^31 elements the index wraps and the GPU reads outside the matrix.
   - The bf16 fallback, `TC=0` and the `*_ptrs` kernels use it.
   - The tensor-core kernels use `long long` (correct).
   - **Fix:** use `long long` and add a host-side overflow check (shares H5's check).
8. **M8. Host pool size overflow returns an aliased block** (`cuda-shim/libtinycudart/hostpool.c:31`, `:72`).
   - `round_up(n, GRAN)` wraps to 0 when `n > SIZE_MAX-4095`.
   - *(probe `hostpool`)* `cudaMallocHost(&p, SIZE_MAX)` returns success, and the next `cudaMallocHost(&q, 4096)` returns the same address (`aliased=1`).
   - **Fix:** check before rounding and return `cudaErrorMemoryAllocation`.
9. **M9. NULL and pre-init dereferences.**
   - `cudaFree(NULL)` as the first CUDA call segfaults *(probe `freenull_first`: ASan SEGV at `tinynv.c:776`)*. `cudaFree(0)` is the common idiom for forcing context creation, and `cudaFree` has no `ensure_init` (`cudart.c:264`).
   - After a failed init, `g_dev` is NULL (`cudart.c:81`), and `cudaMalloc`/`cudaFree`/`cudaMallocHost` pass it into libtinynv, which dereferences it.
   - These calls crash on a NULL out-parameter, where CUDA returns `cudaErrorInvalidValue`:
     - `cudaMalloc(NULL, ...)` (`cudart.c:261`)
     - `cudaGetDevice` and `cudaGetDeviceCount` (`:284-291`)
     - `cudaStreamCreateWithFlags` (`cudart_api.c:121`)
     - `cudaGetDeviceProperties` (`:235`)
     - `cudaDeviceGetAttribute` (`:248`)
     - `cudaDeviceCanAccessPeer` (`:301`)
     - `cudaLaunchKernelExC` with a NULL config or args (`:347-370`)
   - **Fix:** use `pthread_once` init, run an init check in every entry point, and add NULL checks.
10. **M10. Unsynchronised lazy globals besides H4.** *(reading)*
    - The cuBLAS kernel cache and `g_mod_tried` (`cublas.c:31-40`).
    - The `tried` static in `copy2d_kernel` (`cudart_api.c:169-194`).
    - The stats counters.
    - The split-K workspace is per handle, and CUDA allows one handle to be used from several streams in turn. That is safe today only because libtinynv has a single in-order queue (comment in `cublas.c`).
    - **Fix:** `pthread_once` for the caches and atomics for the counters. Document, or lock, per-handle state.
11. **M11. The null device is the silent default.** *(reading)*
    - With `TINYNV_SOCKET` unset, init succeeds with the null device (`libtinynv/src/tinynv.c:462-489`). cudart then presents an RTX 5090 profile (`cudart_api.c:105-116`, a stderr line only).
    - Every call succeeds and nothing computes. The output is whatever was in host memory.
    - The runners set the socket (`tools/serve.sh:40`). A bare run of a `*-null` binary does not.
    - libtinynv's own comment (`tinynv.c:474-477`) says of falling back to the null device when a device was *named*: "That is a far worse outcome than refusing to start, and it is indistinguishable from working until someone checks the numbers." For a public release the same holds when none was named.
    - **Fix:** require an explicit opt-in (for example `ICUDA_NULL_DEVICE=1`) for the null device. Otherwise return `cudaErrorNoDevice`.
12. **M12. Capabilities are advertised that do not exist** (`cudart_api.c:281-284`, `:235-246`; `cudart.c:294-300`). *(reading)*
    - `UnifiedAddressing`, `CanMapHostMemory`, `CanUseHostPointerForRegisteredMem` and `ConcurrentKernels` are 1 from `cudaDeviceGetAttribute`.
    - But `cudaHostRegister` and `cudaHostGetDevicePointer` return NotSupported, `cudaHostAllocMapped` is ignored, and every stream shares one queue.
    - `cudaGetDeviceProperties` reports different values (0) for the same fields.
    - Programs pick zero-copy or UVA code paths from these values and then reach H3 or a failure.
    - **Fix:** report 0 for anything not implemented, and generate the properties and the attributes from one table.
13. **M13. `tinycc` keeps device code in `/tmp` under fixed names** (`cuda-shim/build/tinycc:34`, `:48-49`, `:57`, `:68-69`).
    - Fatbins are `/tmp/tinycc_$base.fatbin` and `/tmp/tinycc-fatbin/`, named by TU only, with no arch or commit.
    - With `TINYCC_REUSE_FATBIN=1`, any non-empty file there is embedded. That allows a plant by another local user or a stale one from another tree.
    - The ssh ControlPath socket is also in `/tmp`, and the remote host's `/tmp` has the same issue.
    - **Fix:** use a per-tree build directory (default under the build output), name each file with arch and source hash, and verify the hash before reuse. Use `mktemp -d` for the remote side.
14. **M14. The host toolchain is unpinned Homebrew LLVM.**
    - `cuda-shim/build/tinycc:10`, `cuda-shim/Makefile:9-12` and `install.sh:116` (`brew install llvm`). The comment in `fetch-cuda-headers.sh` calls it "pinned", which is false. 23.1.5 was measured.
    - Clang's CUDA host ABI (the classic launch stubs, mangling that `canon()` in `cudart.c:35-52` depends on, `-fcuda-include-gpubinary`) changes with LLVM majors.
    - **Fix:** pin the major version, check `clang --version` in preflight, and record it in the build id.
15. **M15. Committed cubins without a reproducible in-tree rebuild.**
    - `cuda-shim/libtinycudart/*.sm_86`/`.sm_120` and the gemm cubins are embedded by `cuda-shim/Makefile:35-41` with no rule that rebuilds them and no hash check.
    - Only gemm sm_120 has a recipe (`cuda-shim/libtinycublas/bf16-20260921/build-gemm-cubin.sh`, which compares hashes on a remote box).
    - These are GPU binaries in a public repo with no provenance.
    - **Fix:**
      - Add a make rule that builds them in the digest-pinned container (H6).
      - Commit a SHA256SUMS file.
      - Add a CI check that the rebuild matches.
16. **M16. Not relocatable, and the release leaks the build user's home path.**
    - Hardcoded `/opt/homebrew`: `cuda-shim/build/link-null.sh:19`, `build-ggml-cuda.sh:52`, `cuda-shim/Makefile:9-12`.
    - The built binaries load `/opt/homebrew/opt/openssl@4/lib/*.dylib` by absolute path (`otool -L`); `LLAMA_OPENSSL` defaults to ON.
    - `-g` embeds 16 `/Users/...` paths in `libtinycudart.a`.
    - `link-null.sh` does all of the following:
      - rebuilds the link command with a `sed` that interpolates `$out` and `$extra` using `#` as the delimiter (`:39`), so `&`, `#` or spaces in a path corrupt it;
      - splits on spaces, losing CMake's quoting (`:26-38`);
      - runs the result through `eval` (`:41`).
    - **Fix:**
      - Locate tools through one configuration step.
      - Build with `-ffile-prefix-map`.
      - Link OpenSSL statically, or turn it off for the shim builds.
      - Rewrite `link-null.sh` to take an argument array (for example from `compile_commands.json` the way `build-backend-reg.sh` does) instead of using `sed`+`eval`.
17. **M17. `setup.sh cuda` reports success after a failed ggml-cuda build** (`setup.sh:117-120`; `cuda-shim/build/build-ggml-cuda.sh:47-56`).
    - `build-ggml-cuda.sh` exits non-zero when any TU fails. But first, if any TU succeeded, it archives the partial object set and repoints `libggml-cuda.a` at it.
    - In `setup.sh` (`set -eu`, `:27`), `sh build-ggml-cuda.sh && sh build-backend-reg.sh` is not the function's last command, so `set -e` does not fire. The `if` that follows returns 0, and so does `setup.sh cuda`.
    - `setup.sh all` then continues to `link` with a partial archive.
    - Reproduced with an eight-line `sh` script: "cuda() returned 0 and the script carried on".
    - **Fix:** use `|| return 1` (or `|| exit 1`) after the build pair. In `build-ggml-cuda.sh`, archive only when `fail -eq 0`.
18. **M18. `install.sh` unzips TinyGPU.app into `/Applications` without verification** (`install.sh:26`, `:139`).
    - There is no SHA-256 check, no `codesign --verify` / team-ID check, and no staging directory. curl sets no quarantine attribute, so Gatekeeper never assesses the app. `unzip -d /Applications` writes straight into the live location. The temp directory leaks when either step fails.
    - Mitigated: the URL names a commit of tinygrad's release repo, so the content is fixed by git unless GitHub or TLS is compromised.
    - **Fix:**
      - Pin a sha256.
      - Extract to `mktemp -d`.
      - Run `codesign --verify --deep --strict` and check the expected Team ID.
      - Then move the app into place.
      - Clean up on a `trap`.

## Low

| id | where | finding | decision |
|---|---|---|---|
| L1 | `cudart_api.c:74-118, :235-299` | GB202 constants (L2 96 MB, 512-bit bus, clocks) are reported for every card. `maxThreadsPerMultiProcessor` is 2048 in props but 1536 in the attribute. On a driver error, props are zero and the call still returns success. | Fix: per-chip table from the driver; propagate the error |
| L2 | `cudart.c:284-291` | `cudaSetDevice` ignores the ordinal and always succeeds. `cudaGetDeviceCount` returns 0 with success when there is no device; CUDA returns `cudaErrorNoDevice`. | Fix: validate the ordinal; return the CUDA error |
| L3 | `cudart_api.c:126` | `cudaEventDestroy` is a no-op that leaks. Its comment is stale: `tinynv_event_destroy` exists (`include/tinynv.h`). | Fix: call it |
| L4 | `cudart_api.c:121-128` | `cudaStreamCreateWithFlags` and `cudaEventCreateWithFlags` ignore flags. `cudaStreamWaitEvent` and `cudaEventRecord` are silent no-ops during a capture. | Fix with M5 |
| L5 | `cudart.c:279-283` | `cudaGetErrorString` names 5 codes; every other code gets a generic string. | Fix: full table |
| L6 | `cudart_api.c:336-344` | The occupancy calculation divides by zero (UB) when block size is 0, and assumes 2048 threads per SM. | Fix: validate; use the driver's value |
| L7 | `cudart_api.c:300` | `cudaDeviceGetPCIBusId`: a negative `len` is cast to `size_t` and passed to `snprintf`, which overflows. | Fix: `len <= 0` gives InvalidValue |
| L8 | `cudart.c:35-52, :62-68`; `hostpool.c:48, :58`; `cublas.c:255, :345, :385`; `fatbin.c:79-96` | `malloc`/`calloc` results are not checked. | Fix |
| L9 | `cudart.c:213-234` | `__cudaUnregisterFatBinary` frees the module but leaves `g_funcs` entries pointing at it. `alt[1024]` truncates long mangled names. `canon()` can make two overloads collide. | Fix: remove the entries; size names dynamically; compare exact names first |
| L10 | `cudart.c:245-249`; `cudart_api.c:133-160` | An unresolved kernel returns `cudaErrorUnknown`; CUDA returns `cudaErrorInvalidDeviceFunction`. An invalid memcpy kind returns InvalidValue; CUDA returns `cudaErrorInvalidMemcpyDirection`. | Fix with M3 |
| L11 | `cudart_api.c:203-211` | `cudaMemcpy2DAsync` checks only `width <= pitch`: no maximum pitch, no `pitch*height` overflow check. | Fix |
| L12 | `cublas.c:104-116`; `gemm.cu` split-K | Split-K counters stay non-zero after an aborted kernel, so the next split GEMM on that handle waits on stale counts. | Fix: reset on error, or before each split |
| L13 | `cublas.c:255-257` | `cublasCreate_v2` does not check calloc, and leaks the handle when it returns NOT_INITIALIZED. | Fix |
| L14 | archives (`nm`) | 39 internal `tinycudart_*`/`tinycublas_*` symbols are exported from the public static libraries. | Fix: hidden visibility, or one prefixed internal namespace |
| L15 | `cudart_api.c:322-334` | `cudaFuncGetAttributes` reports the param bank size as `constSizeBytes`, and `localSizeBytes` is 0. | Fix: from cubin metadata |
| L16 | `cuda-shim/build/sdk.sh:9` | `${TMPDIR:-/tmp}/sdk-probe-$$` is a predictable name when `TMPDIR` is unset. | Fix: `mktemp` |
| L17 | `cuda-shim/build/fetch-cuda-headers.sh:13, :31, :36-37` | The container runs as root with a read-write bind of `DEST` (no `--user`). The install is not atomic, and a partial tree passes the presence check. `cp -R` nests the tree on a re-run. It writes a fake `version.txt` of 12.8 next to 13.0 headers. | Fix: `--user`, extract to a temp dir and rename, write the real version |
| L18 | `setup.sh:54, :112` | `sm_12[0-9]*` accepts any suffix, including `/..`, which flows into `rm -rf "build/shim$SUF/nv"`. The value comes from the user's own environment. | Fix: match an exact list |
| L19 | `setup.sh:66-79` | `clone_at` checks the commit but not a dirty tree, so local edits ship under a pinned commit's name. | Fix: refuse, or show `-dirty` in the build id |
| L20 | `cuda-shim/build/build-ggml-cuda.sh:16, :38, :52` | `set -u` without `-e`. `ls \| xargs` breaks on spaces. `llvm-ar` is hardcoded. The `rm -rf "$OBJ" "$LOGD"` is quoted, but takes `ARCH` from the environment. | Fix with M16 |
| L21 | `cuda-shim/build/tinycc:68`; `spike-cubin.sh` | The remote nvcc command line interpolates `$base` and paths inside single quotes; a quote in a path breaks it. The host is the user's own. | Fix: pass arguments via `printf %q` |
| L22 | `cuda-shim/build/cc-one.sh` | `$TINYCC $INC $DEFS $FA` are unquoted on purpose (splitting), which breaks on spaces in the path. | Fix with M16 |
| L23 | `cuda-shim/build/link-llama-bench.sh` | Hardcoded `openssl 3.6.4` Cellar paths; dev-only. | Do not import |

## Checklist coverage per file (import-plan checklist)

| file | outside lengths | fail-closed errors | threads/locks | no UB | bounded waits |
|---|---|---|---|---|---|
| cudart.c | M2 (wrap) | H1, H3, M3 | H4, M9 | M2 (UBSan) | n/a (driver) |
| cudart_api.c | L11 | H3, M4, M12 | M10 | L6 (div0), L7 | n/a |
| graph.c | ok | M5 | M5 (one global capture) | ok as read | n/a |
| fatbin.c | M1 | M1 | n/a | M1 (OOB read) | n/a |
| hostpool.c | M8 | M8 | ok (mutex) | ok | n/a |
| cublas.c | H5 | H2, H5, M6 | M10 | ok as read | n/a |
| gemm.cu | M7 | n/a | L12 | M7 (int wrap) | split-K spin waits on counters (L12) |
| build scripts | n/a | M17 | n/a | n/a | n/a |

The fds and async-signal-safety rows do not apply to E or F. The shim opens no fds and installs no handlers; libtinynv does both, and the A-B audit covered them.

## Cross-cuts

- **The null device hides the bugs that matter most.** All four shipped tests and every probe run on the null device. There, device pointers are host pointers and a NULL stream means "host". H2, H3 and the host fallbacks in `tinynv.c:823/982/1057` cannot show up there. iCuda needs a fake-device mode whose device addresses are not host-dereferenceable (for example a reserved, `PROT_NONE` VA window), so that these bugs fail in CI.
- **"Silently succeeds" is the main design issue for a public layer.** The no-op calls that return success include `cudaSetDeviceFlags`, `cudaHostUnregister`, `cublasSetMathMode`, `cublasSetWorkspace_v2`, the cluster attributes, `cudaGraphGetNodes` and the null device itself. Each should either do the work or return `cudaErrorNotSupported` / `CUBLAS_STATUS_NOT_SUPPORTED`.
- **Calls that are not implemented fail at link time, which is loud and correct.** Absent entry points include `cudaLaunchKernel` (so nvcc-host-compiled programs are unsupported; only clang's classic ABI works), `cudaStreamQuery`, `cudaEventQuery`, `cudaEventElapsedTime`, `cudaPointerGetAttributes`, `cudaMemcpyToSymbol`, `cudaMemcpy2D`, `cudaDeviceReset` and `cudaGetErrorName`. `__cudaRegisterVar` is a no-op, so `__device__`/`__constant__` variables cannot be reached from the host.
- **Supply chain.** The firmware is hash-pinned (`libtinynv/tools/fetch_firmware.sh:22-33` checks the hash after every fetch, cache copy included). The NV headers are hash-pinned against a committed SHA256SUMS; when an entry is missing they fall back to trust on first use (TOFU). llama.cpp and stable-diffusion.cpp are pinned by full commit (`setup.sh:35-37`). The weak links in the macuda version audited here were the CUDA image (H6), LLVM (M14), the checked-in cubins (M15) and TinyGPU.zip (M18).
- **Root.** Nothing in `setup.sh`, `install.sh` or `cuda-shim/build/*` uses `sudo` or needs root on the host. `fetch-cuda-headers.sh:31` runs its container as root inside the VM with a read-write bind (L17). `tinycc` correctly uses `--user` and `--network=none` with a read-only source mount (`tinycc:64`).

## Per-file verdicts

| file | verdict | one-line reason |
|---|---|---|
| libtinycudart/cudart.c | rewrite | global launch and error state (H1, H4), unsafe init (M9), memcpy direction (H3), wrapping bound (M2) |
| libtinycudart/cudart_api.c | fix | sound structure; needs validation, pointer classification, honest attributes (H3, M4, M12, L1-L7) |
| libtinycudart/graph.c | fix | capture per stream, refusal by mode, end-recording on every path (M5) |
| libtinycudart/fatbin.c | rewrite | unbounded ELF walking; rebuild on the driver's bounded reader and fuzz it (M1) |
| libtinycudart/hostpool.c | fix | good locking and double-free handling; size overflow (M8), unchecked calloc |
| libtinycudart/hostpool.h | keep | interface only |
| libtinycudart/demangle.cpp | keep | thin wrapper on LLVM's itaniumDemangle; pin LLVM (M14) |
| libtinycudart/copy1d.cu, copy2d.cu, keepalive.cu | keep | correct as read; rebuild their cubins in the pinned container (M15) |
| libtinycudart/*.cubin, libtinycublas/gemm*.cubin | rebuild | no provenance (M15); the plain names are symlinks to sm_120 |
| libtinycublas/bf16-20260921/build-gemm-cubin.sh | keep as the basis for M15 | the only cubin rebuild recipe; hash-compares on a remote box; move into the pinned container |
| libtinycublas/bf16-20260921/*, splitk-20260923/* (other files) | do not import | benchmark and evidence records, not build inputs |
| libtinycudart/tinynv_stub.c | do not import | test-only stub |
| libtinycudart/build.sh | do not import | hardcoded `/opt/homebrew` spike build |
| libtinycublas/cublas.c | fix | good type contract; needs argument validation, SetStream mapping, math mode, locking (H2, H5, M6, M10) |
| libtinycublas/gemm.cu | keep, fix one line | tensor-core kernels sound; scalar kernel's `int` index (M7) |
| include/tinynv.h | keep | the A-B contract; add `tinynv_ptr_kind`; refuse NULL streams on hardware (H2, H3) |
| build/tinycc | fix | digest pin (H6), `/tmp` fatbins (M13), quoting (L21) |
| build/sdk.sh | fix | mktemp (L16) |
| build/container-runtime.sh | keep | picks the runtime; fine |
| build/cc-one.sh | keep | intentional splitting; fold into M16 |
| build/fetch-cuda-headers.sh | fix | digest (H6), `--user`, atomic install, real version (L17) |
| build/build-ggml-cuda.sh | fix | archives a partial build (M17), `-e`, tool paths (L20) |
| build/build-backend-reg.sh | keep | `eval` of `shlex.join` from local compile_commands.json is sound |
| build/link-null.sh | rewrite | sed+eval of rebuilt link lines, hardcoded paths (M16) |
| build/link-null-metal.sh, mc-defaults.c | keep | fine |
| build/link-llama-bench.sh | do not import | dev-only, hardcoded Cellar paths (L23) |
| build/spike-cubin.sh | keep, minor fix | digest (H6), remote quoting (L21) |
| cuda-shim/Makefile | fix | cubin rebuild rule and hashes (M15), `-ffile-prefix-map`, `-Werror`, tool paths (M14, M16) |
| setup.sh | fix | failed-build masking (M17), ARCH glob (L18), dirty trees (L19); commit pins good |
| install.sh | fix | TinyGPU.zip verification (M18), image digest (H6), LLVM pin (M14) |
| tools/pick-bin.sh | keep | quoted, refuses an unknown ARCH, never falls back to another family |

Out of scope but a dependency: `cuda-shim/spike/tinycudart_compat.h`, which `tinycc` force-includes into every host compile to declare the classic launch ABI. Import it with `cudart.c`'s rewrite. It was not audited here.

## Recommendation

1. Import `cuda-shim/libtinycublas/gemm.cu`, the copy and keepalive kernels, `hostpool.c/.h`, `demangle.cpp`, `tools/pick-bin.sh` and `container-runtime.sh` with the small fixes listed.
2. Rewrite `cudart.c` and `fatbin.c`. Rewrite cudart.c around three pieces of thread-local or once-initialised state: launch configuration, last error, and init.
3. Fix H1–H5 before any iCuda build is offered to non-ggml programs. Fix H6 before any public binary is built.
4. Build every cubin in the digest-pinned container with committed hashes.
5. Make "not supported" loud everywhere: M11, M12 and the cross-cut list.

## Entry-point inventory

These are the symbols `nm` shows as exported by the scratch-built archives: 63 cudart (including `__cuda*`) and 25 cuBLAS/cuBLASLt, 88 in all.

Status rule:
- **complete**: CUDA's semantics for every argument class it accepts, as read. This excludes the two problems shared by every entry point: error codes collapse (M3) and the last error is global and cleared by success (H1).
- **partial**: works for ggml's use, but ignores arguments or flags, crashes on NULL, or returns different errors from CUDA.
- **stub**: returns a fixed result without doing the operation.

| entry point | status | note |
|---|---|---|
| `__cudaRegisterFatBinary` | partial | M1 parser; NULL crash |
| `__cudaRegisterFatBinaryEnd` | complete | |
| `__cudaRegisterFunction` | partial | 1024-byte name, canon collisions (L9) |
| `__cudaRegisterVar` | stub | no-op |
| `__cudaUnregisterFatBinary` | partial | dangling entries (L9) |
| `cudaConfigureCall` | partial | global state (H4) |
| `cudaSetupArgument` | partial | drops past 4096, wrap (M2) |
| `cudaLaunch` | partial | H4, L10 |
| `cudaLaunchKernelExC` | partial | attrs ignored (M4), NULL crash |
| `cudaLaunchCooperativeKernel` | stub | NotSupported |
| `cudaFuncSetAttribute` | partial | only MaxDynamicSharedMemorySize honoured (M4) |
| `cudaFuncGetAttributes` | partial | L15 |
| `cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags` | partial | L6 |
| `cudaMalloc` | partial | NULL / nodev crash (M9), OOM code (M3) |
| `cudaFree` | partial | first-call crash (M9) |
| `cudaMallocHost` | partial | M8; flags ignored |
| `cudaHostAlloc` | partial | M8; flags (Mapped) ignored |
| `cudaFreeHost` | complete | |
| `cudaHostRegister` | stub | NotSupported |
| `cudaHostUnregister` | stub | success |
| `cudaHostGetDevicePointer` | stub | NotSupported |
| `cudaMallocManaged` | stub | NotSupported |
| `cudaMemcpy` | partial | Default/invalid kind = host memcpy (H3), sync result dropped |
| `cudaMemcpyAsync` | partial | Default misclassifies pageable host memory (H3) |
| `cudaMemcpy2DAsync` | partial | H3, L11 |
| `cudaMemcpyPeerAsync` | partial | not captured (M5) |
| `cudaMemset` | partial | not captured (M5) |
| `cudaMemsetAsync` | complete | |
| `cudaMemGetInfo` | complete | |
| `cudaStreamCreateWithFlags` | partial | flags ignored, NULL crash |
| `cudaStreamDestroy` | complete | |
| `cudaStreamSynchronize` | complete | |
| `cudaStreamWaitEvent` | partial | no-op during capture (L4) |
| `cudaEventCreateWithFlags` | partial | flags ignored |
| `cudaEventRecord` | partial | no-op during capture (L4) |
| `cudaEventSynchronize` | complete | |
| `cudaEventDestroy` | stub | no-op, leaks (L3) |
| `cudaDeviceSynchronize` | complete | |
| `cudaGetDevice` | partial | NULL crash |
| `cudaSetDevice` | partial | ordinal ignored (L2) |
| `cudaGetDeviceCount` | partial | 0 + success on nodev (L2), NULL crash |
| `cudaSetDeviceFlags` | stub | success |
| `cudaGetDeviceProperties` | partial | inconsistent fields, NULL crash (M12, L1) |
| `cudaGetDeviceProperties_v2` | partial | same |
| `cudaDeviceGetAttribute` | partial | false capabilities (M12); unknown attributes refused (good) |
| `cudaDeviceGetPCIBusId` | partial | L7 |
| `cudaDeviceCanAccessPeer` | partial | NULL crash, ordinals ignored |
| `cudaDeviceEnablePeerAccess` | stub | NotSupported |
| `cudaGetLastError` | partial | H1 |
| `cudaPeekAtLastError` | partial | H1 |
| `cudaGetErrorString` | partial | 5 codes (L5) |
| `cudaRuntimeGetVersion` | complete | |
| `cudaStreamBeginCapture` | partial | mode ignored, one global capture (M5) |
| `cudaStreamEndCapture` | partial | leaks graph on NULL out |
| `cudaStreamIsCapturing` | complete | |
| `cudaGraphInstantiate` | partial | M5 |
| `cudaGraphLaunch` | partial | recording exit path (M5) |
| `cudaGraphExecUpdate` | partial | always succeeds |
| `cudaGraphDestroy` | complete | |
| `cudaGraphExecDestroy` | complete | |
| `cudaGraphGetNodes` | stub | 0 nodes, success |
| `cudaGraphNodeGetType` | stub | InvalidValue |
| `cudaGraphKernelNodeGetAttribute` | stub | InvalidValue |
| `cublasCreate_v2` | partial | L13 |
| `cublasDestroy_v2` | complete | |
| `cublasSetStream_v2` | partial | H2 |
| `cublasSetMathMode` | stub | stored, never read (M6) |
| `cublasSetWorkspace_v2` | stub | ignored |
| `cublasGetStatusString` | partial | subset of codes |
| `cublasSgemm_v2` | partial | no validation (H5), TF32 (M6) |
| `cublasSgemmBatched` | partial | H5, eager host readback |
| `cublasSgemmStridedBatched` | partial | H5 |
| `cublasGemmEx` | partial | H5; type contract good |
| `cublasGemmBatchedEx` | partial | H5 |
| `cublasGemmStridedBatchedEx` | partial | H5 |
| `cublasStrsmBatched` | partial | one case served; others refused (good) |
| `cublasLtCreate` | stub | |
| `cublasLtDestroy` | stub | |
| `cublasLtMatmulDescCreate` | stub | |
| `cublasLtMatmulDescDestroy` | stub | |
| `cublasLtMatmulDescSetAttribute` | stub | |
| `cublasLtMatrixLayoutCreate` | stub | |
| `cublasLtMatrixLayoutDestroy` | stub | |
| `cublasLtMatrixLayoutSetAttribute` | stub | |
| `cublasLtMatmulPreferenceCreate` | stub | |
| `cublasLtMatmulPreferenceDestroy` | stub | |
| `cublasLtMatmulAlgoGetHeuristic` | stub | returns 0 algorithms + NOT_SUPPORTED, so callers fall back |
| `cublasLtMatmul` | stub | NOT_SUPPORTED |

Totals: 13 complete, 49 partial, 26 stub (12 cudart, 14 cuBLAS/cuBLASLt).

## Test gaps

What exists: `link_smoke.c` (host pool churn, surface smoke), `cublas_contract.c` (type contract), `splitk_dispatch.c` (plan and workspace count), `batched_capture.c` (pointer arrays under capture), `test_pick_image.c`. All run on the null device. None of these is covered:

1. (red) Last error survives a later success, and is per thread (H1). The probe `lasterr` is the test.
2. (red) `cublasSetStream(h, 0 / 1 / 2)` followed by a GEMM (H2). Needs the non-dereferenceable fake device (cross-cuts).
3. (red) `cudaMemcpy`/`cudaMemcpyAsync` with `cudaMemcpyDefault` from pageable, pinned and device memory, and with an invalid kind (H3).
4. (red) Two threads issuing classic-ABI launches with distinct params; check each launch's recorded params (H4). Needs a recording fake driver.
5. (red) GEMM INVALID_VALUE table: negative m/n/k/batch, small ld, invalid op (H5).
6. (red) `cudaSetupArgument` at offset 4096 and at `SIZE_MAX-3` (M2).
7. (red) `cudaMallocHost(SIZE_MAX)` (M8).
8. (red) `cudaFree(0)` as the first call; NULL out-parameters across the API (M9).
9. libFuzzer on `tinycudart_extract_cubin`, `tinycudart_pick_image` and `tinycudart_cubin_kernels` (M1).
10. Capture: a synchronous `cudaMemcpy` and `cudaMemcpyPeerAsync` inside a capture are refused or recorded; two streams capturing at once (M5).
11. f32 GEMM with `CUBLAS_COMPUTE_32F_PEDANTIC` does not take the TF32 kernel (M6).
12. Build checks: cubin SHA256SUMS match; `setup.sh cuda` exits non-zero on a failed TU (M17); no `/Users` strings in release archives (M16).
13. The whole suite under ASan/UBSan in CI. The scratch run here showed it is clean today, so it can gate.

## Assumptions

- **CUDA semantics.** Assumed from the CUDA Runtime and cuBLAS documentation as I know them, not re-checked against a live NVIDIA stack in this audit:
  - `cudaGetLastError` is per thread and is not cleared by successful calls.
  - `cudaFree(0)` initialises the context and returns success.
  - An invalid kind returns `cudaErrorInvalidMemcpyDirection`.
  - cuBLAS returns `CUBLAS_STATUS_INVALID_VALUE` for negative dimensions or a small `ld`.
  - `cublasSetStream(h, 0)` selects the default stream.
  - The `<<<>>>` configure state is per thread.
- **The classic ABI.** The `<<<>>>` statement that clang generates discards `cudaLaunch`'s return value, so errors reach ggml only through `cudaGetLastError` (H1). Kernels may take up to 32 KiB of parameters since CUDA 12.1 (M2).
- **ggml reachability** was read from the pinned llama.cpp in the macuda tree: `ggml-cuda.cu:3080`, `common.cuh:1438`, and the absence of `cudaMemcpyDefault`.
- **Host-side effects of a NULL stream on a real card** (H2) come from reading `tinynv.c:801-1057`. They were not exercised against hardware.
- **The UBSan and ASan results** come from a sanitizer rebuild of the shim sources at 4dfe821 in a scratch copy, linked against a scratch-built libtinynv.
- **Severity of GPU-side stray accesses** (H3, H4, H5, M7) assumes that module D's MMU-fault handling contains a GPU fault to the card without a host panic.

## Needs a human security review

1. Whether a GPU MMU fault, or a stray GPU write within the card's VA space, can affect the host through TinyGPU or DART. This decides whether H3, H4, H5 and M7 are critical.
2. The trust model for iCuda loading arbitrary programs' fatbins (M1). Is the embedded fatbin outside data?
3. The supply-chain plan: the CUDA image digest (H6), the TinyGPU.app verification and its Team ID (M18), cubin provenance (M15), and the TOFU fallback in `fetch_nv_headers.sh` for missing SHA256SUMS entries.
4. Whether the null device should exist at all in a public build (M11).

## Appendix: probe outputs (null device, sanitizer build)

To rerun, build the probe against the shim archives (as in "What was run") and run each mode with this environment:

```
env -u TINYNV_SOCKET -u TINYNV_PCI TINYNV_WATCHDOG=0 TINYNV_EMERGENCY_BM=0 \
    TINYGPU_APP=/nonexistent/TinyGPU.app TINYGPU_SERVER_SCRIPT=/nonexistent/server.sh TMPDIR=<scratch>/ \
    ./probe_ef <mode>
```

The calls each mode makes (after `cudaMalloc` of three 16 KiB buffers and `cublasCreate` for the GEMM modes):

```
lasterr          cudaLaunchKernelExC(&{grid 1, block 32}, unregistered fn, NULL); cudaMemsetAsync(d,0,64,0); cudaGetLastError()
setuparg         cudaConfigureCall(1,1,0,0); cudaSetupArgument(&u64, 8, 4096)
setuparg_wrap    cudaConfigureCall(1,1,0,0); cudaSetupArgument(&u64, 8, SIZE_MAX-3)
hostpool         cudaMallocHost(&p, SIZE_MAX); cudaMallocHost(&q, 4096); compare p, q
freenull_first   cudaFree(NULL) as the first CUDA call
gemm_neg         cublasSgemm(h, N, N, -128, 64, 64, &1, A, -5, B, 64, &0, C, -7)
gemm_nullstream  cublasSetStream(h, NULL); cublasSgemm(h, N, N, 64, 64, 64, &1, A, 64, B, 64, &0, C, 64)
gemm_perthread   cublasSetStream(h, cudaStreamPerThread); the same Sgemm
```

Output:

```
lasterr: launch=98 memsetAsync=0 getLastError=0 (CUDA would return 98)
setuparg: cudaSetupArgument(offset 4096) = 0 (the argument is dropped)
setuparg_wrap: cudaSetupArgument(size 8, offset SIZE_MAX-3)
  cudart.c:242:54: runtime error: index 18446744073709551612 out of bounds for type 'unsigned char[4096]'
hostpool: cudaMallocHost(SIZE_MAX)=0 p=0x105705000; cudaMallocHost(4096)=0 q=0x105705000; aliased=1
freenull_first: calling cudaFree(NULL) as the first CUDA call
  ERROR: AddressSanitizer: SEGV on unknown address 0x000000000078 ... tinynv.c:776 in tinynv_free
tinynv: would launch tinyblas_gemm_f32_tc sm_120 grid=(4294967295,1,1) block=(128,1,1) smem=0 regs=254, ...
gemm_neg: cublasSgemm(m=-128, lda=-5, ldc=-7) = 0 (cuBLAS returns 7, INVALID_VALUE)
gemm_nullstream: after cublasSetStream(h, 0), cublasSgemm = 13 (cuBLAS runs it on the default stream: 0)
gemm_perthread: cublasSetStream(h, cudaStreamPerThread) then cublasSgemm
  ERROR: AddressSanitizer: SEGV on unknown address 0x000000000002 ... tinynv.c:1400 in tinynv_launch
link_smoke / cublas_contract / splitk_dispatch / batched_capture: 0 sanitizer reports, all pass
```
