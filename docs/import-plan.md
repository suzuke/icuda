# Importing macuda's driver and shim

Nothing from macuda enters iCuda unreviewed. Each module is audited for safety and correctness, then kept, fixed or
rewritten, and only then imported with its tests. Rewriting is acceptable whenever it is the safer design.

Source: macuda `523fe40` — `cuda-shim/libtinynv` (src 18.7k lines, tests 10.3k), `cuda-shim/libtinycudart` (1.4k),
`cuda-shim/libtinycublas` (1.1k), the build glue in `cuda-shim/build` and the link step in `setup.sh`.

## Goal and order

The owner wants a model running on iCuda soon; safety may follow, but **never below macuda's current level** (M1-M7, the
emergency bus-master clear, the watchdog, SIGPIPE handling). So the order follows the path to a first model, riskiest
first, and the transport is designed for a second backend (iCuda's own DriverKit extension) from the start.

| # | Module | macuda files | Why this risk level |
|---|---|---|---|
| A | **Transport**: the PCI interface, the TinyGPU backend, null and replay devices | `include/tinynv_pci.h`, `src/pci_tinygpu.c`, `src/pci_replay.c`, `src/pci_sysfs.c` | Every byte to the card passes here; server loss, SIGPIPE and fd handling live here. Shares the wire protocol with icudad: one validated implementation for both |
| B | **Teardown and loss**: lost latch, rescue, watchdog, the bus-master helper | `src/lost.c`, teardown in `src/tinynv.c`, `tools/tinynv_bmclear.c`, `src/exe_path.h` | The panic class. Signal-handler paths, process spawning |
| C | **Bring-up**: VBIOS, falcons, GSP, firmware, MMU, page tables | `src/dev.c`, `vbios.c`, `flcn.c`, `gsp.c`, `fw.c`, `mmu.c`, `pt.c`, `tensor_unlock.c`, `image.c`, `sha256.c` | Parses data from the card and firmware files; writes the card's memory map |
| D | **Execution**: submission, QMDs, arenas, allocator, cubin loader | `src/exec.c`, `submit.c`, `qmd.c`, `arena.c`, `tlsf.c`, `cubin.c`, `gpu.c` | Largest code (exec.c 3.6k); parses cubins; memory lifetime |
| E | **CUDA layer**: cudart and cublas shims | `libtinycudart/`, `libtinycublas/` | API surface the applications call |
| F | **Build and link**: nvcc in a container, multi-arch, llama.cpp / sd.cpp | `cuda-shim/build/`, `setup.sh` | Reproducibility, relocatable output |

**First model** = A + B + C + D + E + F imported, with A and B fully reviewed and C-E passing the sanitizer/fuzz bar below.
Deeper reviews of C-E continue after the first model, before anything is published.

## Review method (per module)

1. **Audit** (fresh context, security-minded) against the checklist below; findings with file:line, each with a
   keep / fix / rewrite call and the reason.
2. **Decide** keep / fix / rewrite per finding; the main session owns the decision.
3. **Import** with tests: macuda's tests for the module plus a test for every finding (red on the macuda code where
   possible, green on iCuda's).
4. **Machine checks**: build with `-Wall -Wextra -Werror`, run every test under AddressSanitizer and
   UndefinedBehaviorSanitizer, `clang --analyze` clean, and fuzz every parser of outside data (server replies, VBIOS,
   firmware images, cubins) with Homebrew LLVM's libFuzzer.
5. **Verify** with a fresh-context verifier before the module lands on main.

### Checklist

- Every length, offset and count from outside (card, server, files, application) is validated before use, with
  overflow-safe arithmetic.
- Error paths fail closed and release what they took, in the right order (DMA mappings never outlive bus mastering's
  owner).
- Nothing unsafe in signal handlers (async-signal-safe calls only; no malloc, stdio, locks).
- Threads: shared state is locked or atomic. The transport serialises its own ops (each bounded by a deadline); the driver never holds its own locks while waiting on card completion (fences, semaphores, idle).
- File descriptors: CLOEXEC, kept at 3 or above where it matters, never leaked across spawn.
- No undefined behaviour (alignment, aliasing, shifts, signed overflow).
- A wedged or lost card cannot hang a process forever: every wait has a bound and a message.

## Audit status (2026-11-20)

Update 2026-11-23: `tensor_unlock.c` is now available in an optional `TENSOR_UNLOCK=1` build, with the GPL-2.0-only
origin documented in `NOTICE`. This does not close the independent review item below or establish live-card validation.

| Module | Report | Critical / high / medium / low |
|---|---|---|
| A, B | docs/audit/A-B-transport-teardown.md | 1 / 5 / 8 / 17 |
| C | docs/audit/C-bringup.md (tensor_unlock.c excluded: the reviewing agent was stopped by a model safeguard; not imported until reviewed or rewritten) | 0 / 4 / 9 / 16 |
| D | docs/audit/D-execution.md | 0 / 9 / 7 / 18 |
| E, F | docs/audit/E-F-shim-build.md | 0 / 6 / 18 / 23 |

Update 2026-11-25: E/F fix status checked against the iCuda codebase (docs/audit/E-F-status.md).
All 6 high and 17 of 18 medium findings are fixed. The one open medium is M18 (TinyGPU.app Team ID
verification), deferred to phase 3. The CUDA image is now pinned by digest (H6), cubin hashes are
committed (M15), and the null device requires explicit opt-in (M11).

Update 2026-11-25: A/B and D fix status checked against `b85ca96`, and the critical and high rows of each table then
attacked by a fresh-context verifier (docs/audit/A-B-status.md, docs/audit/D-status.md). The fixes were made during the import of
2026-11-19/20; this is the tabulation and a re-check by reading. D-H5, D-H9 and `tinynv_module_unload` running
without `g_lock` (found in this check, not in the audit) were then fixed the same day, on the fake exec only (merge
`a259fa1`). Open: D-M5, D-M6, A/B M8 (latent), and the two `connect()` calls without a deadline under A/B H2
(unverified).

## Must be settled before any public release

1. Whether application GPU code can reach host memory: kernels share the GPU address space with the driver's rings, arena and semaphores (audit D), and a stray GPU address from the shim (audit E/F H3-H5, M7) would then be critical. Until settled, application kernels are treated as untrusted and the question stays open. (Note: H3-H5 and M7 are fixed in iCuda's code, but the architectural question remains.)
2. ~~Supply chain: CUDA build image pinned by digest; hash and Team ID check of TinyGPU.app; cubin provenance with recorded hashes; no trust-on-first-use fallback (audit E/F H6, M18).~~ Mostly settled 2026-11-25: H6 fixed (digest pin), M15 fixed (cubin hashes), TOFU fallback removed. Remaining: M18 (TinyGPU.app Team ID check, phase 3).
3. tensor_unlock.c: reviewed by a human or rewritten. Update 2026-12-01: the owner chose to run the module on the agent audit ([audit/tensor-unlock-audit.md](audit/tensor-unlock-audit.md)) and the run book without a human review, and the card run passed (FP16 GEMM 1.46x at 4096³, 1.45x at 8192³). The human review has not been done; this item stays open. Licensing decided by the owner on 2026-12-02: the MIT repository keeps the GPL-2.0-only module side by side, set out in the README's Licence section.
4. ~~Default behaviour with no GPU present must fail, not report success (audit E/F M11).~~ Fixed 2026-11-25: null device requires ICUDA_NULL_DEVICE=1.
5. A fresh-context check of each audit report before its module's import lands.
