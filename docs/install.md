# Install from zero

Traditional Chinese version: [install.zh-TW.md](install.zh-TW.md). The two versions are kept in sync.

This guide starts from a bare Mac and covers every step up to "the first model running on the eGPU". Each step has a way to check it. If a step fails, stop there. Do not skip it.

Last updated: 2026-11-30. Verified on a Mac15,9 (M3 Max) + macOS 15.5 + RTX 3060 (GA106).

On 2026-11-30 the guide was walked once from a fresh GitHub clone (main `c78013a`), on the author's machine, where the dependencies had long been installed: the check in step 3, steps 4–8, and step 12 up to the point where `sd-cli` is built. The firmware, model, llama.cpp and stable-diffusion.cpp were really downloaded over the network. The problems that walk found have been fixed in this guide: the old ioreg check in step 1 did not find the card even on a working machine, and its two current commands were run afterwards on the same machine; `make gate` in step 5 first stopped because four tests failed, and after the fixes it ended in `gate: PASS (reduced: ...)` in the same clone (main plus those fixes). The installs in step 2 and the `docker pull` in step 3 were not redone (the tools and the image were already there). Steps 9–11 were not run in that walk; they were verified on the card earlier, and each step gives its date.

## 0. Hardware

| Item | Requirement |
|---|---|
| Mac | Apple Silicon (M1/M2/M3/M4), a Thunderbolt/USB4 port |
| eGPU enclosure | A Thunderbolt enclosure (tested: Razer Core X V2) |
| NVIDIA card | GA10x Ampere (tested: RTX 3060 GA106). Firmware for Ada and Blackwell is pinned but not yet tested on a card |

Plug in the enclosure and check that the device shows up in "System Information → Thunderbolt".

## 1. Install TinyGPU

iCuda currently talks to the card through the DriverKit extension of [TinyGPU](https://github.com/tinygrad/tinygpu_releases).

1. Download `TinyGPU.app` from tinygpu_releases and put it in `/Applications/`.
2. Open it once so the system loads the dext, then allow `org.tinygrad.tinygpu.driver2` in "System Settings → General → Login Items & Extensions → Driver Extensions".
3. Check:

```sh
ioreg -c IOPCIDevice -r -d 1 | grep '"vendor-id" = <de100000>'
# There must be at least one line "vendor-id" = <de100000>: this is NVIDIA's 0x10de, printed by ioreg as little-endian bytes.
# The test machine's RTX 3060 prints two lines (the card itself and its audio function).

ioreg -r -n tinygpu -d 1 | grep '"CFBundleIdentifier" ='
# Should print "CFBundleIdentifier" = "org.tinygrad.tinygpu.driver2"
```

The first command checks that the card is enumerated on PCI. The second checks that TinyGPU's dext is attached to the card. If either prints nothing, go back and check the enclosure and the extension approval.

## 2. Install the software dependencies

```sh
# Xcode Command Line Tools (git, make, cc, python3 and so on; the Homebrew installer also installs them if they are missing)
# If they are already there, xcode-select -p prints a path (for example /Library/Developer/CommandLineTools) and there is nothing to install
xcode-select -p || xcode-select --install

# Homebrew (if not installed yet)
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

# LLVM 23 (iCuda's host CUDA compiler) and cmake (used in steps 8 and 12 to build llama.cpp and stable-diffusion.cpp)
brew install llvm cmake

# A Docker engine (nvcc runs in a container; no NVIDIA driver needed), for example Docker Desktop:
# https://www.docker.com/products/docker-desktop/

# Check the versions
/opt/homebrew/opt/llvm/bin/clang --version   # needs major 23
cmake --version
docker --version                              # needs Docker Engine
```

Use only Homebrew's LLVM. **Do not** install the CUDA Toolkit or an NVIDIA driver: everything comes from the pinned image in Docker.
The other commands used (curl, shasum, perl, plutil, xxd) come with macOS. `hf` and git-lfs are not needed.

Docker: the 2026-11-30 walk used the Docker engine provided by OrbStack (`docker context show` prints `orbstack`, Docker 29.4.0).
Docker Desktop also provides the `docker` command, but it was not tested this time. Whichever you use, the `docker` command must be on PATH.
If Apple's `container` command is on PATH, the toolchain picks it first (`toolchain/container-runtime.sh`) and then refuses with
`Apple 'container' is untested with this pipeline` (`toolchain/lib.sh`). In that case run `export CONTAINER_RUNTIME=docker` first.

What needs the network: installing Xcode Command Line Tools, Homebrew and Docker; the image in step 3 (Docker Hub); the clone in step 4 and the sources in steps 8 and 12 (github.com);
the firmware in step 6 (gitlab.com); the model in step 7 and the `llama-server` web UI in step 8 (huggingface.co).

## 3. Pull the CUDA Docker image

This is the largest download (about 7 GB). Once it is pulled, the steps that use nvcc run in a local container (`--network=none`) and download nothing more. For the other steps that need the network, see the list at the end of step 2.

```sh
docker pull --platform linux/arm64 \
  nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266
```

Check:

```sh
docker image inspect \
  nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266 \
  --format '{{.Os}}/{{.Architecture}} {{.Id}}'
# Should print linux/arm64 sha256:eeb4252f... (or sha256:b7ae301d..., depending on the storage backend)
```

## 4. Clone and set up

```sh
git clone https://github.com/suzuke/icuda.git
cd icuda
```

Set up the CUDA headers and the shim cubins (extracted from the local Docker image, no network):

```sh
bash toolchain/setup.sh --with-tests
```

This creates, under `build/cuda/`:
- `cuda-13/include/`: the CUDA 13.0 headers
- `shim-cubins/`: 8 shim cubins (4 each for sm_86 and sm_120; `setup.sh` always builds both)
- `driver-fixtures/`: fixture files for the driver tests

Check:

```sh
bash toolchain/verify-cubins.sh
# Should print "verify-cubins: 8 of 8 cubins match ..."
```

## 5. Build the driver and the proxy

```sh
nice -n 19 make -j2
```

This compiles `libicuda` (the driver), `icudad` (the proxy daemon), `icuda-supervise` (the supervisor), `icuda-bmclear` (the emergency clear tool), and all the tests.

Check (you can skip this while you have no firmware yet, and come back after step 6):

```sh
ICUDA_FW_DIR="$PWD/build/firmware" nice -n 19 make -j2 gate
```

`make gate` runs `all`, `test` (including `test-toolchain`), `test-card-mock`, `test-asan` and `analyze` in order, that is the offline tests, the mock card tests, the sanitizers and the static analysis, and stops at the first failure (`toolchain/gate.sh`).

Firmware: the command above sets `ICUDA_FW_DIR`, and gate only checks that this directory exists. If the directory does not exist, it prints `gate: firmware directory missing` and ends with `gate: FAILED at firmware`, without running a single test. Without `ICUDA_FW_DIR`, gate uses `build/firmware` and first runs `fetch-firmware.sh --verify` (which checks every chip); if that fails, it also ends with `FAILED at firmware`. So finish step 6 before running it. Also, the firmware test in `test` needs the two gb202 images (`libicuda/test/drv/test_fw.c`), so step 6 must fetch every chip.

`analyze` uses the `clang` on PATH. The list of known issues (`libicuda/test/drv/analyze-baseline-*.txt`) matches Apple clang 17 on the test machine. If you put
Homebrew's `/opt/homebrew/opt/llvm/bin` first on PATH, the LLVM 23 analyzer reports one item on the list under a different name, and `analyze` fails
(this really happened on 2026-11-30). When you run gate, make sure `clang` is `/usr/bin/clang`.

Time: on 2026-11-30 on the M3 Max, with a machine load of about 9–12, one full run took about 30 minutes.

The `gate: summary` at the end lists the result of each step first, then the optional items that were not run. On a first install that follows this guide, all of the lines below appear, and that is normal:

- `gate: boot-trace replay: not run (ICUDA_TRACE unset)`: needs a recorded boot trace
- `gate: test_global: not run (ICUDA_NV_FIXTURES)` and `gate: test_thread_limit: not run (ICUDA_NV_FIXTURES)`: need files extracted from NVIDIA's libraries
- `gate: cubin corpus: not run (ICUDA_CUBIN_CORPUS)` and `gate: reference image: not run (ICUDA_NORM_CUBIN)`
- `gate: 12.8 fixtures: 5 missing (...)`: optional CUDA 12.8 fixtures, which `setup.sh` does not produce

How to supply these inputs is in [docs/build.md](build.md). According to `toolchain/gate.sh`, when everything passes the last line is `gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE unset; missing 5 CUDA 12.8 fixtures)`; you only get `gate: PASS (full)` with a boot trace.

## 6. Get the firmware

The firmware is NVIDIA's GSP-RM images. It is not in git.

```sh
# Download the images for every chip (10 files, about 64 MB, from linux-firmware on gitlab.com)
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware"

# Or copy them from a firmware directory you already have (no network):
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" \
  --from /path/to/existing/firmware
```

Check:

```sh
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" --verify
# The last line should be "fetch-firmware: all 10 image(s) under .../build/firmware match their pins"
```

`--chip ga102` fetches only the 4 GA10x files, but it saves little: the largest one, `gsp-570.144.bin` (63.6 MB), is shared by three chip families,
so ga102 alone is still 63.7 MB, against 64.2 MB for everything (`toolchain/firmware.manifest`). If you fetch only ga102, the check also needs `--chip ga102`
(without it, it fails with `6 image(s) missing or wrong`), and the gate in step 5 does not pass (see step 5 for why). Fetching everything is recommended.

## 7. Get the model

```sh
# Download Qwen2.5-0.5B from Hugging Face (about 644 MB, apache-2.0)
bash toolchain/fetch-model.sh

# Or copy a model file you already have:
bash toolchain/fetch-model.sh --from /path/to/qwen2.5-0.5b-instruct-q8_0.gguf
```

The script checks the SHA-256 and refuses the file if it does not match.

## 8. Build the CUDA programs (pipeline)

This step compiles 208 ggml-cuda translation units with nvcc in Docker, then links llama.cpp. In the 2026-11-30 walk (`--jobs 2`, with other load on the machine at the same time) the whole pipeline took about 21 minutes, about 18 of them for the 208 TUs.

```sh
# Get llama.cpp (pinned version 401563f10)
bash toolchain/fetch-llama.sh          # clone from GitHub (needs the network), or
bash toolchain/fetch-llama.sh --from /path/to/existing/llama.cpp  # copy from a local git repo

# For the RTX 3060, build the three sm_86 archives separately into build/sm86
nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 \
  build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a

# Run the full pipeline (the driver libraries are in build/sm86)
export ICUDA_LIB_DIR="$PWD/build/sm86"
nice -n 19 bash toolchain/pipeline.sh \
  --arch sm_86 \
  --llama "$PWD/third_party/llama.cpp" \
  --jobs 2 \
  cubins headers llama ggml reg link
```

`--jobs 2` lets cmake run at most two compiles at once and nvcc at most two containers at once, in line with the `-j2` of the other builds in this guide. Without it, `pipeline.sh` defaults to 8.

The `make -j2` in step 5 uses the default `SHIM_ARCH=sm_120`, so the cubins embedded in `libicudart.a` and `libicublas.a` are sm_120, which the 3060 cannot run.
The pipeline's link step just links the archives in `ICUDA_LIB_DIR` and does not check which cubin architecture they embed, so you have to build them separately with `SHIM_ARCH=sm_86` into `build/sm86`.

(This part was revised on 2026-11-25 by checking the code against the method from `docs/first-model.zh-TW.md` that had already run on the card. On 2026-11-30 it was followed once on a fresh clone, and all four executables were built.)

Set `--arch` for your card:

| Card | arch |
|---|---|
| RTX 3060/3070/3080/3090 (GA10x) | `sm_86` |
| RTX 4060/4070/4080/4090 (AD10x) | `sm_89` |

Ada (sm_89) has no shim cubins of its own; for Ada you have to set `SHIM_ARCH=sm_86` by hand. There is no record of this combination being built or run.

Note: the `llama-server` web UI is downloaded at build time (by the `llama-ui-assets` target of `cmake --build`, not at configure),
as prebuilt files from `ggml-org/llama-ui` on huggingface.co (3.5 MB on 2026-11-30, with a SHA-256 check).
According to `scripts/ui-assets.cmake` in the pinned llama.cpp, a failed download only prints a warning: `llama-server` is still built, just without the embedded web UI
(this case has not actually been tried). `llama-simple`, `llama-bench` and `test-backend-ops` need no extra download.

Check:

```sh
ls build/cuda/sm_86/bin/
# Should show llama-bench, llama-server, llama-simple, test-backend-ops
```

## 9. Install the LaunchAgent (recommended)

This installs a resident per-user service: `icuda-supervise` supervises `icudad`, and `icudad` owns the TinyGPU connection and manages bus mastering.

```sh
# Write the plist and copy the executables to ~/.local/
bash launchd/install.sh \
  --i-understand-this-writes-a-launch-agent \
  --prefix "$HOME/.local" \
  --own-server \
  --enable-cold-helper

# Load it (needs the card at hand)
launchctl bootstrap "gui/$(id -u)" \
  "$HOME/Library/LaunchAgents/local.icuda.icudad.plist"
```

`--own-server` makes the supervisor start TinyGPU's server itself. `--enable-cold-helper` also copies `icuda-cold`, so that icudad checks, at startup and after each program ends,
whether resident firmware is still left on the card, and resets the card if so (details in the Optional cold helper section of [launchd/README.md](../launchd/README.md)).
The service that [docs/support.md](support.md) lists as tested is this setup with both on (verified on the card on 2026-11-23, see launchd/README.md), and it is what the test machine runs now. With it, the supervisor's grace is 240 seconds
and launchd's `ExitTimeOut` is 410 seconds; without `--enable-cold-helper` they are 100 seconds and 270 seconds (`launchd/install.sh`).

Check:

```sh
launchctl print "gui/$(id -u)/local.icuda.icudad"
# Should show state = running

grep -E 'listening on|bus master off|confirmed in' ~/Library/Logs/icuda/icudad.log | tail -5
# Right after startup you should see these lines (... is paths and milliseconds).
# They are written from the source of icudad/icudad.c, not checked against a real log:
#   icudad: listening on ...
#   icudad: clear: PCI_COMMAND read ...: bus master off
#   icudad: upstream session N confirmed in ... ms: the server is serving it, bus master read back off
```

To stop the service:

```sh
launchctl bootout "gui/$(id -u)/local.icuda.icudad"
```

## 10. Run the first model

Make sure the service is running. The shortest path is `icuda` at the repository root:

```sh
./icuda doctor                  # this is tools/preflight.sh; the last line must be VERDICT: OK
./icuda run build/cuda/sm_86/bin/llama-simple \
  -m models/qwen2.5-0.5b-instruct-q8_0.gguf -p "The capital of France is" -n 32
```

`icuda run` first checks that the program is an executable file, the service socket exists, `build/firmware` exists, and the last line of preflight is
`VERDICT: OK` (`--no-preflight` skips only the preflight check). If all pass, it runs your program with `nice -n 19`, with
`TINYNV_SOCKET`, `TINYNV_FW_DIR` and `TINYGPU_APP` set, and passes the arguments to the program unchanged. Programs you build yourself work the same way: `./icuda run ./your-program`.

To type `icuda` from any directory, put a symbolic link in a directory already on your PATH, for example
`ln -s "$PWD/icuda" ~/bin/icuda`; it finds the repository through the link. `quiesce`, `smi` and `install` are not written yet.
`icuda` is tested with stubs (`test/icuda-cli-test.sh`) and was run once on the card on 2026-11-29 (GA106, main `727bb9d`):
`icuda doctor`, `icuda run` (with `llama-simple`) and `icuda sd`.
`icuda serve` and `icuda bench` have not been run on the card through `icuda`.

Without `icuda` (this skips preflight and does not use `nice -n 19`):

```sh
TINYNV_SOCKET="$HOME/Library/Application Support/icuda/icudad.sock" \
TINYNV_FW_DIR="$PWD/build/firmware" \
  build/cuda/sm_86/bin/llama-simple \
  -m models/qwen2.5-0.5b-instruct-q8_0.gguf \
  -p "The capital of France is" \
  -n 32
```

Expected: the model loads, 25 layers are offloaded to "GA106 (sm_86)", then 32 tokens are printed. If the output begins with "Paris", it works.

Performance for reference (RTX 3060, 0.5B q8_0): about 250–300 t/s eval.

## 11. Local OpenAI-compatible server (optional)

If step 8 built `llama-server`, `examples/llama-server/serve.sh` can start a server on the card that listens only on 127.0.0.1.
`./icuda serve start`, `./icuda serve stop` and so on hand their arguments to this script unchanged, with the same effect:

```sh
examples/llama-server/serve.sh start     # runs preflight first, waits for /health to return 200
examples/llama-server/serve.sh test      # sends one chat request, prints the answer and tokens/s
examples/llama-server/serve.sh status
examples/llama-server/serve.sh stop      # sends one SIGTERM only, to the recorded pid
```

The client base URL is `http://127.0.0.1:8080/v1`. Only one `start` can run at a time (there is a lock). While the server is running, do not start other GPU programs.
The script has been run on the card once (2026-11-29, 0.5B model: start, test, status, stop while idle). What has and has not been tested is in [examples/llama-server/README.md](../examples/llama-server/README.md).

## 12. Generate an image: stable-diffusion.cpp's sd-cli (optional)

Step 8 must be done first (sd-cli reuses the `libggml-cuda.a` and `ggml-backend-reg.cuda.o` from that pipeline run; Docker is not needed again).

```sh
# Get stable-diffusion.cpp (pinned version 59c23bce); its ggml links to third_party/llama.cpp/ggml
bash toolchain/fetch-sd.sh          # clone from GitHub (needs the network), or
bash toolchain/fetch-sd.sh --from /path/to/existing/stable-diffusion.cpp  # copy from a local git repo

# Build the CPU sd-cli, then link it with iCuda's libraries into build/cuda/sm_86/bin/sd-cli
export ICUDA_LIB_DIR="$PWD/build/sm86"
nice -n 19 bash toolchain/sd.sh --arch sm_86 --jobs 2

# Generate an image on the card (bring your own SD 1.5 model file; default path models/sd/v1-5-pruned-emaonly.safetensors)
examples/sd/run.sh                  # or ./icuda sd (the same script, arguments unchanged)
```

`sd.sh` applies the patch in `toolchain/patches/` (so that stable-diffusion.cpp compiles against llama.cpp's ggml). It refuses when: the checkout is not at the pinned version; `ggml` does not link to the top-level `ggml` of the pinned, unmodified llama.cpp, or that `ggml` has untracked files; the checkout has untracked files (outside `ggml` and the build directory); the working tree, compared with the pinned version, is neither identical nor exactly the result of applying this patch. `--sd` and `--build` accept any path; only `fetch-sd.sh` restricts it to `third_party`.
Only one setup has been run on the card, once each (2026-11-29: SD 1.5, 512x512, 4 steps, txt2img). Results, limits and the comparison method are in [examples/sd/README.md](../examples/sd/README.md).

## Troubleshooting

| Problem | Cause | Fix |
|---|---|---|
| `setup.sh` says it cannot find the image | The Docker image was not pulled, or the ID does not match | Go back to step 3 |
| `make gate` prints `gate: FAILED at firmware` | `ICUDA_FW_DIR` is set but the directory does not exist; or it is not set and `build/firmware` does not pass `--verify` for every chip | Fetch the firmware for every chip as in step 6, then run the command from step 5. `gate: PASS (reduced: ...)` is a normal result and has nothing to do with the firmware (see step 5) |
| pipeline link fails "ICUDA_LIB_DIR" | The environment variable is not set | `export ICUDA_LIB_DIR="$PWD/build/sm86"` (build the three archives in `build/sm86` first, as in step 8) |
| `llama-simple` says "no GPU: null device" | Wrong socket path, or the service is not running | Check `TINYNV_SOCKET` and `launchctl print` |
| "this binary carries sm_120 code" | The cubin arch does not match the card: the pipeline's `--arch` is wrong, or `ICUDA_LIB_DIR` points to archives built with the default `SHIM_ARCH=sm_120` | The pipeline's `--arch` must match your card (`sm_86` for an RTX 3060), and `ICUDA_LIB_DIR` must point to `build/sm86`, built with `SHIM_ARCH=sm_86` |
| DART fault / panic | Bus mastering was not cleared | Do not bypass icudad to talk to TinyGPU directly |
| `sh tools/preflight.sh` prints `VERDICT: ABORT` with the reason `a new dext instance since the record` (for example after a reboot) | The dext instance is newer than the last record. Every boot starts a new dext instance; within the same boot, it means the card was re-enumerated. The parentheses say which one it is | First have a person confirm the cause (why the Mac rebooted, whether the card was replugged). Only if that is fine, run `sh tools/dart-stale.sh --clear`, then run preflight again |
| preflight says `DART error data ABSENT but a snapshot exists`, and the ABORT reason is `nub re-enumerated since the DART snapshot` | The nub was re-enumerated after the DART snapshot was recorded | Have a person look first, then run `sh tools/dart-stale.sh --clear`, then run preflight again. `--clear` deletes the DART snapshot and the dext instance record. The dext instance record is recorded again automatically by the next preflight; the DART snapshot is not, only `sh tools/dart-stale.sh "<reason>"` writes it. Run `--clear` only when preflight itself asks for it; do not run it when the reason is `new DART error data` |
| `sh tools/preflight.sh` prints `VERDICT: ABORT` with the reason `N dext instances in this boot: reboot the Mac before any GPU step or replug` | 5 or more dext instances have built up in this boot (each time the card disconnects and is re-enumerated, an old instance leaks; upstream tinygpu_releases#2 reports a kernel panic on the 8th). With 2 to 4 it only prints `WARNING`, not ABORT | Reboot the Mac. Do not replug or power-cycle the enclosure first. `dart-stale.sh --clear` does not clear this reason; only a reboot does |

## Tensor unlock (optional, GPL-2.0-only)

On GA10x consumer cards the firmware limits the tensor core speed. The tensor unlock lifts the limit with a SEC2 exploit. On 2026-11-18, on the test machine's RTX 3060, macuda
measured these FP16 GEMM speed ratios: 1.45x for 4096³, 1.44x for 8192³, 1.10x for 2048³. On 2026-12-01 the iCuda port (`TENSOR_UNLOCK=1`) reproduced it on the same card: 1.09x, 1.46x and 1.45x.

```sh
# Build only libicuda (with the tensor unlock)
nice -n 19 make -j2 B=build/tensor TENSOR_UNLOCK=1 libicuda

# The shim is not affected by the tensor unlock; copy it from build/sm86 of step 8
cp build/sm86/libicudart.a build/sm86/libicublas.a build/tensor/
```

At pipeline link time, use `ICUDA_LIB_DIR="$PWD/build/tensor"`. At run time, set `TINYNV_TENSOR_UNLOCK=1` to turn it on; `=0` clears its enable bits;
unset or empty leaves the selectors alone. The default build refuses `TINYNV_TENSOR_UNLOCK=1` before it boots the card.

Note: this is licensed GPL-2.0-only and is not in the default build.
