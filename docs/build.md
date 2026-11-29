# Build pipeline (module F)

Status 2026-11-24: the pipeline links iCuda's card-validated `llama-simple` and `llama-bench` against the in-tree
libicuda and shim. Module F of docs/import-plan.md; findings from docs/audit/E-F-shim-build.md are cited as H6,
M17, and so on.

## Prepare the local CUDA inputs

Run these commands from the repository root using the local digest-pinned CUDA image:

```sh
bash toolchain/setup.sh --with-tests  # includes driver test fixtures
```

The scripts write under `build/cuda` by default. Make uses the outputs without invoking Docker. To reuse
another worktree's outputs, pass absolute paths to the corresponding directories:

| Make variable | Directory to reuse |
|---|---|
| `CUDA_INC` | `build/cuda/cuda-13/include` |
| `SHIM_CUBIN_DIR` | `build/cuda/shim-cubins`, containing `shim/kernels` and `shim/cublas` |
| `DRIVER_FIXTURE_DIR` | `build/cuda/driver-fixtures`, containing the CUDA 13.0 fixture files |
| `NV_FIXTURES` | Optional CUDA 12.8 fixtures, with relative paths from `toolchain/driver-fixtures.manifest` |

Make verifies the shim cubins before embedding and checks the driver fixtures before use, including when a path
override is set. The driver suite names and counts each skipped CUDA 12.8 test case, and `make fuzz-d` names and
counts the optional seeds it omits. `ICUDA_NV_FIXTURES` is the separate override for the NVIDIA library extracts.

## Offline gate

Run `nice -n 19 make -j2 gate` to build and run the offline test, mock-card, sanitizer, and static analysis suites. It stops at the first failure. `make test` includes the toolchain tests.

Set `ICUDA_FW_DIR` to the firmware directory, or place the pinned images in `build/firmware` using `bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware"` before running the gate. The gate verifies the default directory and never downloads firmware. Set `ICUDA_TRACE` to the prefix of a recorded boot trace (`<prefix>.trace` and its associated files) to run boot replay; `GATE_REQUIRE_TRACE=1` (or any nonempty value other than `0`) makes it mandatory. With the trace unset or its `.trace` file missing, the gate reports a reduced pass and the reason. The summary also names optional NVIDIA fixtures (`ICUDA_NV_FIXTURES`), the extra cubin corpus (`ICUDA_CUBIN_CORPUS`), and reference image (`ICUDA_NORM_CUBIN`) when their tests do not run. A full pass means the boot trace ran; the other optional inputs can still be absent.

## Pipeline

```
pins.env ──► lib.sh (pins, digest check, container wrapper, ARCH list, LLVM check, safe rm)
                │
 cubins ........ verify-cubins.sh   shim cubins vs cubins.manifest        (build-cubins.sh rebuilds them)
 headers ....... fetch-cuda-headers.sh   pinned image ──► out/cuda-13/{include,bin,version.txt}
 llama ......... llama.sh           pinned llama.cpp ──► <llama>/build-null (CPU-only, static, OpenSSL off)
 ggml .......... build-ggml-cuda.sh ──► cc-one.sh ──► tinycc, once per TU (208 TUs at 401563f10)
                   device: nvcc in the pinned image ──► out/<arch>/fatbin/<tu>.fatbin
                   host:   clang++ --cuda-host-only, fatbin embedded ──► out/<arch>/obj/<tu>.o
                   ──► out/<arch>/libggml-cuda.a + fatbins.sha256 + build-info.txt   (only if every TU compiled)
 reg ........... build-backend-reg.sh  ──► out/ggml-backend-reg.cuda.o
 link .......... link-llama.sh      CMake's link.txt as an argv + the CUDA objects ──► out/<arch>/bin/<target>
```

`toolchain/pipeline.sh --arch sm_86 --llama <llama.cpp> [step ...]` runs the steps in that order. Every step's exit
status is fatal, which fixes M17: macuda's `setup.sh cuda` returned 0 after a failed TU. All outputs go to
`build/cuda` by default (override the pipeline tree with `ICUDA_OUT`), which git ignores. The installed shim cubins and driver fixtures default to `build/cuda/shim-cubins` and `build/cuda/driver-fixtures`, independently of `ICUDA_OUT`. With the default `B=build`, `make clean` removes `build/cuda`, including CUDA headers, cubins and fixtures; rerun `bash toolchain/setup.sh --with-tests` afterward, or use the reuse overrides below.

**Layout.** The sources (scripts, `pins.env`, the manifests, `toolchain/test/`) live in `toolchain/`, which git
tracks. `build/` stays pure output, as it is for the rest of the Makefile.

`make clean` removes `$(B)` with a plain `rm -rf`, after refusing any B that is:
- empty, `.`, `..` or absolute;
- climbing out of the tree, or starting with `-`;
- holding files that git tracks.

`test/make-clean-test.sh` checks this on a decoy tree. On f314381 (which used git-based deletion and kept the
pipeline under `build/`), 7 of its 8 cases were red, including `B=` deleting every ignored file and `make clean`
deleting `build-asan/`.

**Arguments.** ARCH is explicit and comes from an exact list: `sm_86`, `sm_89`, `sm_120a` or `multi`. There is no
`ioreg` detection and no `sm_12[0-9]*` glob (L18). Every script takes `--help`, and every script that runs anything
takes `--dry-run`, except `cc-one.sh`. That is an xargs worker; `build-ggml-cuda.sh --dry-run` shows the `tinycc`
command it runs. A dry run prints the exact commands and calls no docker, `cc` link test, brew or `ioreg`. That was
checked with logging stand-ins for each tool on PATH: the log stayed empty.

## What is pinned, and how

| input | pin | where | enforced by |
|---|---|---|---|
| CUDA image (nvcc and headers) | `nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266`; local Id `sha256:eeb4252fbb86de4ecf06e3a8624ea75d2060f5f476e9cd05656dc1de359ae953`; linux/arm64; CUDA 13.0.3 (nvcc V13.0.88) | `toolchain/pins.env` | `lib.sh`: `repo@digest` only, `--pull=never`, `--network=none`, `--user uid:gid`; the image must already be local and its Id must match; unpinned is refused |
| llama.cpp | `401563f10ec60754e688cd3165c1343cf4be9642`, no local edits | `pins.env` | `icb_check_llama` (L19); `ICUDA_ALLOW_DIRTY=1` builds it, marked `-dirty` |
| demo/card-test model | Qwen2.5-0.5B-Instruct q8_0, revision `9217f5db79a29953eb74d5343926648285ec7e67`, apache-2.0, size and SHA-256 pinned | `pins.env` | `toolchain/fetch-model.sh`; staged download, size/hash gate, atomic rename |
| host LLVM | major 23 (23.1.5 measured) | `pins.env` | `icb_llvm` (M14) |
| shim cubins | SHA-256 of each locally built cubin, with source SHA-256 and nvcc arguments | `toolchain/cubins.manifest` | `verify-cubins.sh`, `build-cubins.sh` (M15) |
| driver fixtures | SHA-256 of the CUDA 13.0 outputs and optional CUDA 12.8 inputs, with sources and recipes | `toolchain/driver-fixtures.manifest` | `build-driver-fixtures.sh`, `verify-driver-fixtures.sh` |
| ggml-cuda sm_86 fatbins | 208 sha256s | `toolchain/ggml-cuda-sm_86.fatbins` | `verify-cubins.sh --fatbins`; 2 rows reproduced, 206 observed only |
| macOS SDK | not pinned; chosen by a link test | `sdk.sh` | `SDKROOT` is honoured or refused |

**Where the digest came from.** Local state only. On this Mac:

```
docker image inspect nvidia/cuda:13.0.3-devel-ubuntu24.04 --format '{{json .RepoDigests}} {{.Id}}'
```

It printed the RepoDigest the image was pulled by, plus the classic-store Id. Whether that digest names the multi-arch
index or the arm64 manifest cannot be told offline. Either way `repo@digest` is content-addressed.

`lib.sh` accepts either the pinned Id or the digest itself as the local Id. Docker's containerd store reports the
latter.

**Fetching the image on another machine.** This needs the network, and the pipeline never does it:

```
docker pull --platform linux/arm64 nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266
```

With no image present, every script stops and prints that command.

**Escape hatches.** Each is off by default and loud when used.

- `ICUDA_ALLOW_UNPINNED=1` builds from the tag, or from `ICUDA_CUDA_IMAGE`. It prints a warning and records
  `pinned=0` in build-info.
- `ICUDA_ALLOW_UNTESTED_RUNTIME=1` allows Apple's `container` runtime. None of the flags above has been run with it,
  `--pull=never` included, so it is refused by default.
- `ICUDA_ALLOW_LLVM_MISMATCH=1` allows a different LLVM major version.
- `ICUDA_ALLOW_DYLIB=1` allows non-system dylibs. The binary is then not relocatable.

**Removed routes around the pin.**
- The ssh / remote-nvcc backend (`TINYCC_HOST`).
- `CUDA_INCLUDE_SRC` and the ssh header copy.
- `TINYCC_REUSE_FATBIN`, along with the fixed-name fatbins in `/tmp` (M13). Every ggml build now compiles its device
  half.

## Cubin provenance

The shim's locally built cubins, listed by path within `SHIM_CUBIN_DIR`:

| cubin | sha256 | bytes | first model | nvcc (in the pinned image) |
|---|---|---|---|---|
| shim/kernels/copy1d.sm_86.cubin | c16f5785e70d53be92df58900e216fb60ea3f8bc2344d065570d104322594174 | 6312 | yes | `-cubin -O3 -arch=sm_86` |
| shim/kernels/copy2d.sm_86.cubin | f8baee6dcf668c444d80371311a1f8432fcc852c66266cf864e93d7771dfdce3 | 10600 | yes | `-cubin -O3 -arch=sm_86` |
| shim/kernels/keepalive.sm_86.cubin | bd01c9f97cdf1ffaf835c16e9041ee5dc5aba6b7d2a18060d777c3cadf19b72f | 3496 | yes | `-cubin -O3 -gencode arch=compute_86,code=sm_86` |
| shim/cublas/gemm.sm_86.cubin | 1d23ebba4df2c17b4038d17b8600a3c559c05115564641228db56edf9ff86c94 | 1822752 | yes | `-cubin -O3 -arch=sm_86` |
| shim/kernels/copy1d.sm_120.cubin | 03a644f4a55d702f0aa2bf969fa0e716fcf89e2d948f42f0bbcddc7e0ede4c58 | 8056 | no | `-cubin -O3 -arch=sm_120` |
| shim/kernels/copy2d.sm_120.cubin | 5a7bc3c6cd2b3475e0e9e605d8e06a0a7156b769b949224e0798a4d2b10bde50 | 17976 | no | `-cubin -O3 -arch=sm_120` |
| shim/kernels/keepalive.sm_120.cubin | 4136f2092f12c11766e6cd7ecb4cbbe4019d4ec8d685375d2d0fb90f919ed961 | 5600 | no | `-cubin -O3 -gencode arch=compute_120a,code=sm_120a` |
| shim/cublas/gemm.sm_120.cubin | de246e2dfde763d2463974a513893d1917615cbf68bc001af69273c28ad2a8da | 2265248 | no | `-cubin -O3 -arch=sm_120` |

**All 8 are built here and reproduced** (2026-11-20, branch feat/first-model): `toolchain/build-cubins.sh --arch all
--twice` built each row from its source in this tree, in the pinned image (`--network=none`, `--user`, source mounted
read-only), twice, and the two builds were byte-identical.

- `copy1d`, `copy2d`, `keepalive`: the sources are byte-identical to macuda 4dfe821's and so are the cubins (the
  manifest's earlier hashes, of macuda's git blobs, are unchanged).
- `gemm`: built from the M7-fixed `gemm.cu`, so it is new. Against macuda's `gemm.<arch>.cubin` the same 34 kernels are
  present and only the two scalar kernels, `tinyblas_gemm_f32` and `tinyblas_gemm_f32_ptrs`, have different code, on
  both architectures. M7's host guard in `cublas.c` is removed with this rebuild.

`shim/shim.mk` and `test_pick_image` use the cubins in `SHIM_CUBIN_DIR` after `verify-cubins.sh --arch all` has
checked every hash. `test-shim-red` builds macuda's old host shim with the same verified GPU images.

**ggml-cuda, sm_86: all 208 TUs rebuilt** (2026-11-20, `build-ggml-cuda.sh --arch sm_86 --jobs 8`, 434 s, 208 of 208
compiled, archive written; `ICUDA_COMPAT_H=shim/include/icudart_compat.h`, llama.cpp 401563f10 clean, read-only):

- `verify-cubins.sh --fatbins build/cuda/sm_86/fatbin`: **203 of 208 byte-identical** to the manifest (macuda's
  observed-local build); 5 differ, all `template-instances/fattn-tile-instance-*`: dkq96, dkq112, dkq256, dkq512,
  dkq576. (The first full build had 6; a `--only` rebuild of dkq72 came out identical to macuda's.)
- **Kernel names and counts are the same in all 208**: 10229 kernels (`.text.<name>` PROGBITS sections of each
  fatbin's ELF), the same name set per TU on both sides. In the TUs that differ, the differences are in one or two
  `flash_attn_tile` kernels' code and their `.nv.info`, `.symtab` and `.debug_frame`.
- **nvcc is not deterministic on these TUs: shown by controlled repeats for dkq96, dkq512 and dkq576; dkq112, dkq256
  and dkq72 rest on one differing rebuild each.** Same input, same pinned image (local id eeb4252fbb86, `--pull=never --network=none`), plain
  `nvcc --fatbin -gencode arch=compute_86,code=sm_86` with the build's macros, three runs each:
  dkq96 gave 3 different hashes (fresh verifier, 2026-11-20); dkq512 gave 2 (c23f7a82... twice, which is also our
  build's, and be9130c4...); dkq576 gave 2 (b6fd5f04..., then 3b181fd4... twice, our build's). dkq72 differed in the
  first build and matched macuda's in the rebuild. dkq112 and dkq256 differed between the first build and the `--only`
  rebuild (a third set of bytes), which is the same kind of evidence but not a controlled three-run repeat. So the
  mismatch is not an input difference, and byte identity cannot be the check for these TUs. The manifest's status
  column is left as it was (`observed-local`, two `reproduced`); the other 200 were not separately marked.

## How to verify

```
toolchain/verify-cubins.sh                                   # local shim outputs: 8 of 8
bash toolchain/verify-driver-fixtures.sh required            # local CUDA 13.0 fixture outputs
toolchain/verify-cubins.sh --fatbins build/cuda/sm_86/fatbin                   # a fresh build: 202 of 208 (nvcc, above)
toolchain/build-cubins.sh --arch all --twice                 # rebuild in the pinned image: 8 of 8 reproduced (53 s here)
shellcheck -x -P SCRIPTDIR toolchain/lib.sh toolchain/tinycc toolchain/*.sh toolchain/test/*.sh test/make-clean-test.sh
make test-toolchain                                      # the toolchain tests (also part of make test)
```

### Optional/dev-only comparison

When a separate macuda development baseline checkout exists, this comparison is optional and is not part of an iCuda build:

```sh
toolchain/verify-cubins.sh --fatbins ../macuda/cuda-shim/build/fatbin-sm_86   # reference bytes only
```

`verify-cubins.sh` checks the whole manifest before it reads any file. It rejects:
- a path listed twice;
- an absolute path, or one with an empty, `.` or `..` component;
- a malformed arch, sha256 or size.

In `--root` mode the root is resolved once. A symlink at any component below it fails the row.
`toolchain/test/verify-cubins-test.sh` covers each of these on synthetic files. On f314381, a repeated row, `..`, `.`
and a symlinked parent directory were all accepted.

`pins.env` accepts only its nine pin keys, each once. Every switch that loosens a check (`ICUDA_ALLOW_*`,
`ICUDA_CUDA_IMAGE`) is read from the environment only. All checks run under `LC_ALL=C`.
`toolchain/test/pins-test.sh` covers this. On f314381, `ICUDA_ALLOW_UNPINNED=1` with `ICUDA_CUDA_IMAGE=evil/image`
written into pins.env produced a run of `evil/image:latest`. An uppercase-hex digest under `en_US.UTF-8` was
already refused there; that case is kept as a guard.

`verify-cubins.sh` also fails, and exits 1, on each of these (each was checked on a scratch copy):

- a flipped byte;
- a missing file;
- a symlink at a listed path;
- a fatbin count that differs from the manifest;
- a manifest with no matching rows.

The pin was also checked to refuse each of these:

- an empty or malformed digest;
- an `ICUDA_CUDA_IMAGE` override;
- a wrong local Id;
- an absent image (the docker image count is unchanged, so nothing was pulled);
- a `pins.env` value carrying `$(...)`;
- Apple `container`;
- an ARCH of `sm_120/..`.

## Link plan for llama.cpp

`link-llama.sh` replays CMake's `link.txt` for one target of the CPU-only static tree. It runs the line as an argv and
makes three edits:
- `-isysroot <sdk>` after argv[0];
- the `-o` operand replaced;
- before the single `libggml.a`, in this order:

```
out/ggml-backend-reg.cuda.o      ggml's registry with GGML_USE_CUDA (build-backend-reg.sh)
out/<arch>/libggml-cuda.a        needs ggml core (after it) and the CUDA API (the shim)
$ICUDA_LIB_DIR/libicudart.a      cudart shim     } PLANNED names: ICUDA_CUDART_LIB / ICUDA_CUBLAS_LIB override
$ICUDA_LIB_DIR/libicublas.a      cublas shim     }
$ICUDA_LIB_DIR/libicuda.a        the driver (libtinynv's successor): ICUDA_DRIVER_LIB overrides
$LLVM/lib/libLLVMDemangle.a      demangle.cpp's itaniumDemangle
```

Then CMake's own `libggml.a libggml-cpu.a libggml-base.a -lm -framework Accelerate`.

**What the link expects from the in-tree libraries:**

- **The shim archives** define every `cuda*` / `cublas*` / `__cuda*` symbol that `libggml-cuda.a` leaves undefined.
  `link-llama.sh` checks this before linking (`llvm-nm`; the port of macuda's `make coverage`). macuda's shim defined
  88 such symbols.
- **`libicuda.a`** defines whatever the shim calls. In macuda that is 37 `tinynv_*` functions (`nm -u` on
  `libtinycudart.a` and `libtinycublas.a`), among them `tinynv_init`, `tinynv_malloc`, `tinynv_launch`,
  `tinynv_module_load`, `tinynv_stream_*`, `tinynv_event_*`, `tinynv_graph_*`, `tinynv_memcpy_*` and
  `tinynv_set_download_kernel`. If the port renames them, the shim rewrite and the driver must agree; the linker
  reports any gap.
- **The cubins.** The shim archive embeds `copy1d`, `copy2d`, `keepalive` (cudart) and `gemm` (cublas) for the card's
  family. Its build (module E's Makefile) must take them from files that pass
  `verify-cubins.sh --arch <sm_86|sm_120>`, or from `build-cubins.sh` output.
- **`ICUDA_COMPAT_H`.** The header `tinycc` force-includes into every host compile, to declare the classic launch
  ABI. It defaults to this tree's `shim/include/icudart_compat.h`; set `ICUDA_COMPAT_H` only to test an explicit
  alternate header.

**Relocatability (M16).**
- `llama.sh` configures with `LLAMA_OPENSSL=OFF` and `-ffile-prefix-map`.
- `tinycc` maps the ggml tree and this repository.
- `link-llama.sh` refuses any non-system dylib in the link line. It then refuses the output too, unless `otool -L`
  lists only `/usr/lib` and `/System`.
- The dry run against macuda's existing `build-null` tree refused its `/opt/homebrew/Cellar/openssl@4` dylibs, as
  intended.

The output is linked to a temporary name and renamed on success.

**Targets for the first model:** `llama-simple`, `llama-server`, `llama-bench`, `test-backend-ops`
(`pipeline.sh link`, into `out/<arch>/bin`).

**`--only` rebuilds.** `build-ggml-cuda.sh --only` adds to objects from an earlier run. It refuses unless that run's
`build-info.txt` (pins, LLVM, arch) and `defs.txt` (macros) match the current ones.

## Disposition of every module F row (audit E/F, per-file verdicts)

| macuda file | verdict | here |
|---|---|---|
| build/tinycc | fix | ported: H6, M13, L21 (ssh backend removed), M14, M16 |
| build/sdk.sh | fix | ported: L16 (mktemp); the 26.2/26.5 candidate list dropped |
| build/container-runtime.sh | keep | ported unchanged; acceptance moved to lib.sh (Docker only, by default) |
| build/cc-one.sh | keep, fold into M16 | ported: L22 (no unquoted lists; macros from a file) |
| build/fetch-cuda-headers.sh | fix | ported: H6, L17 (--user, atomic, real version); the local and ssh sources removed |
| build/build-ggml-cuda.sh | fix | ported: M17, L20 |
| build/build-backend-reg.sh | keep | ported; Python runs the argv itself instead of `eval` |
| build/link-null.sh | rewrite | rewritten as link-llama.sh (M16) |
| build/link-null-metal.sh, mc-defaults.c | keep | **deferred**: Metal + CUDA split, not on the first model's path |
| build/link-llama-bench.sh | do not import | not imported (L23) |
| build/spike-cubin.sh | keep, minor fix | ported: H6, L21; needed when libtinynv's tests are imported |
| libtinycublas/bf16-20260921/build-gemm-cubin.sh | basis for M15 | generalised into build-cubins.sh, in the pinned image |
| cuda-shim/Makefile | fix | **deferred to module E's import**: it builds the shim; its `coverage` check is in link-llama.sh and its cubin hash check is verify-cubins.sh |
| setup.sh | fix | build and link parts ported as llama.sh and pipeline.sh (M17, L18, L19); `sd` and its sd-cli link ported as sd.sh, with fetch-sd.sh (pin `ICUDA_SD_COMMIT`, macuda's patch in `toolchain/patches/`; see the stable-diffusion.cpp section below). **Not ported**: `deps`' NVIDIA headers (libicuda's import), `split`, `stage`. The GSP firmware is fetched by `toolchain/fetch-firmware.sh` (written for iCuda: pins in `toolchain/firmware.manifest`, checked against the driver's by `toolchain/test/fetch-firmware-test.sh`) |
| install.sh | fix | **not ported**: an installer, not the build. Its M18 fix (TinyGPU.app sha256, codesign and Team ID, staging, trap) and H6's `image pull` belong to phase 3's `icuda install`; the pull line becomes the digest command above |
| tools/pick-bin.sh | keep | **obsolete**: design.zh-TW.md ships one multi-arch binary set, with no `bin`/`bin-<arch>` split to choose between |

## llm.c (FP32 CUDA programs)

`toolchain/fetch-llmc.sh` clones karpathy/llm.c into `third_party/llm.c` at `ICUDA_LLMC_COMMIT` (pins.env) and
refuses a dirty or differently pinned checkout. `toolchain/build-llmc.sh --arch sm_86` compiles
`test_gpt2_fp32.cu` and `train_gpt2_fp32.cu` with `tinycc`, checks that the shim defines every `cuda*`/`cublas*`
symbol they need, and links each with `libicudart.a`, `libicublas.a`, `libicuda.a` and `libLLVMDemangle.a` into
`<ICUDA_OUT>/<arch>/bin/{test_gpt2fp32cu,train_gpt2fp32cu}` (refusing non-system dylibs), with `build-info.txt` and
`fatbins.sha256` beside it. `ICUDA_LIB_DIR` names the library directory; `ICUDA_CUDA_HOME` can point at another
tree's `cuda-13`. The llm.c sources are built as pinned. Two differences from llm.c's own Makefile: nvcc runs without
`--use_fast_math` (tinycc's fixed flags), and the host compile force-includes `toolchain/llmc-host-compat.h`. That
header adds a host `int` `max`, which nvcc's headers declare `__host__ __device__` and clang's CUDA mode keeps
device-only (`train_gpt2_fp32.cu:1030` calls `max` from host code; neither program calls `min` from host
code). The data (GPT-2 124M weights, debug state, tokenizer, tinyshakespeare) is not fetched by any script; the
programs read it from their working directory.

[examples/llm-c](../examples/llm-c/README.md) has the data download and a `run.sh` for both programs.

Built 2026-11-26 (iCuda `6ae82fd`): 21 and 22 shim symbols needed, all defined. The result on the card is in
[support.md](support.md).

## stable-diffusion.cpp (sd-cli)

macuda's method (`setup.sh` `sd()` and `link()`): stable-diffusion.cpp is built CPU-only against llama.cpp's ggml, then
`sd-cli`'s CMake link line is replayed with the CUDA objects of the llama.cpp pipeline. No Docker step: the
`libggml-cuda.a` and `ggml-backend-reg.cuda.o` that `pipeline.sh ggml reg` wrote under `ICUDA_OUT` are reused, so run
the llama.cpp pipeline first.

```sh
bash toolchain/fetch-sd.sh [--from LOCAL_GIT_REPO]       # third_party/stable-diffusion.cpp at ICUDA_SD_COMMIT
ICUDA_LIB_DIR="$PWD/build/sm86" nice -n 19 bash toolchain/sd.sh --arch sm_86 --jobs 2   # build, then link
```

- `fetch-sd.sh` clones leejet/stable-diffusion.cpp at `ICUDA_SD_COMMIT` (59c23bce, the commit macuda built) into
  `third_party/stable-diffusion.cpp`, replaces the empty `ggml` submodule directory with a symlink to
  `../llama.cpp/ggml`, and refuses a destination outside `third_party` or an existing checkout at another commit. The
  webp, webm and web-frontend submodules are not fetched.
- `sd.sh` checks, before any step: the checkout's HEAD is `ICUDA_SD_COMMIT`; `ggml` is a symlink that resolves to the
  `ggml` directory at the top of a llama.cpp checkout, which is at `ICUDA_LLAMA_COMMIT` with no tracked edits and no
  untracked (or ignored) file under `ggml`; the checkout has no untracked or ignored file outside `ggml` and the build
  directory; and its working tree, compared with HEAD (`ggml` excluded), is either identical or byte for byte what
  `toolchain/patches/stable-diffusion.cpp-upstream-ggml.patch` (macuda's, 5 files) produces on the pinned commit. It
  applies the patch in the first case. The index is not compared: staged changes count only through the working tree.
  `--sd` and `--build` take any path; only `fetch-sd.sh` keeps the checkout inside `third_party`. The patch renames
  ggml's precision calls (`ggml_prec_set_acc`), replaces the removed `ggml_diag_mask_inf`, makes the loader refuse fp8
  weight files and makes the int8 tensorwise and convrot paths abort: those exist only in leejet's ggml fork.
- `build`: `cmake -DCMAKE_BUILD_TYPE=Release -DSD_BUILD_SHARED_LIBS=OFF -DGGML_METAL=OFF -DGGML_NATIVE=ON` (macuda's)
  plus `-DSD_WEBP=OFF -DSD_WEBM=OFF -DSD_SERVER_BUILD_FRONTEND=OFF`, so configure reads no submodule and runs no pnpm;
  target `sd-cli` only, in `<checkout>/build-null` (`--build`). ggml's BLAS default (Accelerate) is kept as macuda had
  it; the reused registry object, built from llama.cpp's BLAS-off tree, does not register it.
- `link`: `link-llama.sh --llama-build <build> --target-dir examples/cli --target sd-cli`, into
  `<ICUDA_OUT>/<arch>/bin/sd-cli` (`--out`). The binary carries the libicuda build id of `ICUDA_LIB_DIR`.

Built 2026-11-29 (iCuda `a2038a7`, sm_86): all 84 `cuda*`/`cublas*` symbols `libggml-cuda.a` needs are defined, no
non-system dylib. The archive and registry object were the existing ones, built at `3bcd545` (2026-11-25); that
archive's `fatbins.sha256` matches 202 of the 208 manifest rows, and the 6 that differ are fattn-tile instances (dkq96,
dkq112, dkq256, dkq320, dkq512, dkq576), the class "Cubin provenance" shows nvcc does not reproduce. A user's own
`pipeline.sh ggml` builds a fresh archive, which `sd.sh` links instead. The card result is in
[support.md](support.md) and [examples/sd](../examples/sd/README.md).

## Not run, or untested

Updated 2026-11-25. This list was first written before libicuda and the shim archives existed. Items that have run
since then say so, with the date and the record.

- **The link step against iCuda's own libraries.** Done for sm_86. The first model on iCuda (2026-11-20) was
  llama.cpp linked against the in-tree `libicuda.a`, `libicudart.a` and `libicublas.a`, with nothing of macuda linked;
  it decoded on the card on 2026-11-20 (0.5B) and 2026-11-21 (7B) (docs/roadmap.md, the "First model" notes). The
  2026-11-24 card client (`llama-simple`, `llama-bench`) was built with `pipeline.sh` against the same libraries
  (docs/support.md). Before the libraries existed, the non-dry path of `link-llama.sh` was run once in the scratchpad,
  with stand-ins. macuda's `libtinycudart.a`, `libtinycublas.a` and `libtinynv.a` (shim-sm_86) were copied in under
  the planned names, beside macuda's `libggml-cuda.sm_86.a` and registry object, against macuda's `build-null` tree.
  - `llama-simple` linked: 267848152 bytes, `otool -L` showing only libSystem, Accelerate and libc++.
  - The coverage check found all 84 `cuda*`/`cublas*` symbols, and it refused a `libicublas.a` with none of them.
  - A link against an empty `libicuda.a` failed on `_tinynv_init` and left no file behind.
- **A full ggml-cuda build.** Done for sm_86 on 2026-11-20: 208 of 208 TUs compiled and the archive was written (see
  "ggml-cuda, sm_86" above). Before that, only 2 of 208 TUs had been built, and the "not archiving: 1 objects and 2
  fatbins for 208 TUs" refusal was observed.
- **`build-backend-reg.sh`.** No separate record of its run. Its output, `out/ggml-backend-reg.cuda.o`, is one of the
  objects `link-llama.sh` links (the link plan above), and the linked sm_86 clients exist.
- **`llama.sh`.** Run in the 2026-11-24 clean-clone check of the install guide (docs/roadmap.md, phase 2: setup, make,
  gate, and the pipeline's cubins, headers and llama steps).
- **Apple's `container` runtime.** Refused by default. Not run.
- **Clang told CUDA 13.0.3.** macuda wrote 12.8. `fetch-cuda-headers.sh` tells clang the image's own version unless
  `ICUDA_CLANG_CUDA_VERSION` is set. The record of the 2026-11-20 sm_86 build (208 of 208 TUs compiled) names no such
  override. `ICUDA_CLANG_CUDA_VERSION=12.8.0` restores macuda's value if a TU fails on 13.0.3.
- **`multi`, `sm_89` and `sm_120a`** ggml builds. Not run: no recorded run as of 2026-11-25.

Advanced setup: run `bash toolchain/fetch-cuda-headers.sh`, `bash toolchain/build-cubins.sh --install`, and `bash toolchain/build-driver-fixtures.sh` individually when needed. `bash toolchain/setup.sh --force` rebuilds, and `--dry-run` shows the steps.
