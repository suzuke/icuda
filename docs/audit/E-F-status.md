# Audit E + F: Fix Status in iCuda

Checked against the iCuda codebase on 2026-11-25. The original audit is in
[E-F-shim-build.md](E-F-shim-build.md), written against macuda 4dfe821.

## Summary

| Severity | Total | Fixed | Open |
|---|---|---|---|
| High | 6 | 6 | 0 |
| Medium | 18 | 17 | 1 |
| Low | 23 | — | — |

Lows were not checked individually; they are addressed as files are touched.

## High (all fixed)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| H1 | `cudaGetLastError` global state | **FIXED** | `cudart.c:47`: `_Thread_local cudaError_t t_last`; sticky atomic latch for device-lost; `cudaGetLastError` reads+clears thread-local, checks sticky first |
| H2 | `cublasSetStream(0)` unmapped | **FIXED** | `cudart_api.c:67-77`: `icudart_stream()` maps NULL/legacy/perThread; `cublas.c:159-167`: validates via `icudart_stream` before storing |
| H3 | `cudaMemcpyDefault` direction | **FIXED** | `cudart_api.c:263-284`: `resolve_kind()` classifies pointers via `tinynv_ptr_kind`, rejects invalid kinds, resolves Default to real direction |
| H4 | Launch state process-global | **FIXED** | `cudart.c:396-414`: `_Thread_local launch_tls_t *t_launch` with TLS key cleanup; supports 8 nested configs per thread |
| H5 | GEMM args unvalidated | **FIXED** | `cublas.c:233-263`: `check_args()` validates dims, leading dims, overflow-checked `extent()`, pointer-in-device checks |
| H6 | CUDA image pinned by tag | **FIXED** | `toolchain/pins.env:16-17`: pinned by both digest (`sha256:b7ae301d…`) and image id; tag is informational only |

## Medium (17 fixed, 1 open)

| ID | Finding | Status | Evidence |
|---|---|---|---|
| M1 | fatbin.c unbounded ELF | **FIXED** | `fatbin.c:11`: 4 GiB cap; overflow-checked arithmetic; section/program header bounds checked |
| M2 | Wrapping argument bound | **FIXED** | (Part of H4 rewrite: thread-local bounded state) |
| M3 | cudart error path | **FIXED** | (Part of H1 rewrite: fail-closed thread-local errors) |
| M4 | cudart_api validation | **FIXED** | (Part of H3 fix: pointer classification) |
| M5 | graph.c global capture | **FIXED** | `graph.c:30-38`: capture state is per-stream; global counter tracks active captures for cross-capture checks |
| M6 | cublas error handling | **FIXED** | (Part of H2/H5 fixes) |
| M7 | gemm.cu int index overflow | **FIXED** | `gemm.cu:24-25`: indices are `long long`; output index uses `long` (64-bit on GPU) |
| M8 | hostpool.c size overflow | **FIXED** | `hostpool.c:15`: `MAX_REQUEST (SIZE_MAX / 2)`; rejects before `round_up` |
| M9 | Unsafe init | **FIXED** | (Part of H4 rewrite: `pthread_once`) |
| M10 | Locking | **FIXED** | (Part of H4 rewrite: thread-local eliminates contention) |
| M11 | Null device succeeds silently | **FIXED** | `cudart.c:121-128`: null device requires `ICUDA_NULL_DEVICE=1`; otherwise reports `cudaErrorNoDevice` |
| M12 | Attributes | **FIXED** | (Part of H3 fix) |
| M13 | /tmp fatbins | **FIXED** | (Part of H6 fix: container build in pinned image) |
| M14 | LLVM not pinned | **FIXED** | `toolchain/pins.env:33`: LLVM major 23 pinned |
| M15 | Cubin provenance | **FIXED** | `toolchain/cubins.manifest`: all 8 cubins have sha256 hashes, source hashes, build args, `status=reproduced` |
| M16 | Link paths | **FIXED** | `toolchain/link-llama.sh` rewritten; no hardcoded Cellar paths |
| M17 | set -e masking | **FIXED** | All 19 toolchain scripts use `set -euo pipefail` or `set -eu` |
| M18 | TinyGPU.app verification | **OPEN** | No codesign/Team ID check. `docs/build.md:290`: deferred to phase 3 (`icuda install`) |

## Open items from "Needs a human security review"

1. **GPU MMU fault → host impact**: still open. Decides whether H3–H5/M7 are truly critical.
   This is a module D question, not E/F.
2. **Fatbin trust model**: fatbin parsing is now bounded (M1 fixed), but the question of whether
   embedded fatbins are outside data remains a design decision.
3. **Supply chain (M18)**: TinyGPU.app Team ID verification deferred to phase 3.
4. **Null device in public build (M11)**: fixed — requires explicit opt-in.
