# iCuda

**Your CUDA programs, unmodified, on your Mac.**

![A Mandelbrot set computed on the card; each tile is coloured by the GPU core group that computed it](examples/hello-cuda/sm_map.png)

- An NVIDIA card in a Thunderbolt box, plugged into an Apple Silicon Mac.
- Your CUDA source code is not changed.
- The GPU driver is iCuda's own. There is no NVIDIA driver for macOS.

## Does it work?

| Program | Status |
|---|---|
| llama.cpp | Runs. Same output bytes as the CPU. Its own test suite passes all 20588 cases the CUDA backend supports. |
| Karpathy's llm.c (FP32 programs) | Runs. Fine-tunes GPT-2 124M from the unmodified source. [Example](examples/llm-c/README.md) |
| Your own `.cu` file | Runs. A 40-line example, and the 90-line program that drew the picture above: [hello-cuda](examples/hello-cuda/README.md) |
| NVIDIA's own cuda-samples | 42 of 197 pass their own check on the card, unmodified. 62 build; most of the rest need APIs iCuda lacks or a window. [Scoreboard](docs/cuda-samples.md) |
| stable-diffusion.cpp | `sd-cli` runs (SD 1.5, 512x512, 4 steps; one card run). The image is close to the CPU's (PSNR 44.5 dB) and byte-identical with CUDA graphs on and off. Built against llama.cpp's ggml with a small source patch (API renames; fp8 weights and int8 tensorwise/convrot paths refused). Other models and modes not tried. [Example](examples/sd/README.md) |
| whisper.cpp | Not tried yet. |
| PyTorch | Not planned for now. |

## Is it fast?

Reading a long prompt: **about 3 to 5 times faster than the Mac's own GPU** in these runs.

| Prompt length (7B model) | RTX 3060 through iCuda | M3 Max (Metal) |
|---|---|---|
| 2,048 tokens | about 2,300 tokens/s | 470 to 800 tokens/s |
| 8,192 tokens | about 2,000 tokens/s | 410 to 610 tokens/s |
| 16,384 tokens | about 1,700 tokens/s | 310 to 400 tokens/s |

- Not a controlled comparison: the machine was busy, and busier during the Metal runs. [Details](docs/bench-results.md)
- A quiet-machine pair is still to be measured.
- Generating text: no fair comparison yet. Do not expect it to be faster.

## Is it safe?

- A small daemon, `icudad`, owns the card.
- Tested: `kill -9` on a program in the middle of decoding. `icudad` shut the card's memory access off. No panic.
- 90-minute soak through `icudad`, with the predecessor's client programs: 846 runs, 0 kernel faults.
- Not covered by the soak: crashes under load, a stuck server. [Details](docs/roadmap.md)

## Limits

- Alpha. Tested on exactly one combination: one Mac (M3 Max, macOS 15.5), one card (RTX 3060), one enclosure.
  [Support matrix](docs/support.md)
- The install guide has been walked only on the author's own machine (most recently on 2026-11-30, from a fresh
  GitHub clone, with the dependencies already installed).
- One program at a time. Do not run macuda programs (macuda is iCuda's predecessor, which talks to the TinyGPU server
  directly) or a second TinyGPU server next to it.
- Needs [TinyGPU](https://github.com/tinygrad/tinygpu_releases), tinygrad's signed driver extension, to reach the card.
  The transport is built so that an own extension can replace it.
- If `icudad` itself dies, the kernel logs one DART fault before the card is shut off. No panic followed in the tests.

## Try it

1. Install: [step-by-step guide](docs/install.md) (also in [Traditional Chinese](docs/install.zh-TW.md))
2. Smallest example: [hello-cuda](examples/hello-cuda/README.md)
3. A real model: [llama-bench](examples/llama-bench/README.md)
4. A local OpenAI-compatible server: [llama-server](examples/llama-server/README.md)
5. An image: [sd-cli](examples/sd/README.md)

The short path, from the repository root once the service runs:

```sh
./icuda doctor                  # tools/preflight.sh; it must end in VERDICT: OK
./icuda run ./your-program      # preflight, then your CUDA program at nice 19 with the service socket
./icuda serve start             # examples/llama-server/serve.sh start
```

- `icuda run` refuses when the program is not an executable file, the service socket or `build/firmware` is missing,
  or preflight does not end in `VERDICT: OK` (`--no-preflight` skips only that last check).
- `icuda serve`, `icuda sd` and `icuda bench` hand their arguments to `examples/llama-server/serve.sh`,
  `examples/sd/run.sh` and `examples/llama-bench/run.sh` unchanged. `sd` and `bench` do not run preflight.
- `icuda doctor` is `tools/preflight.sh`. `icuda version` prints the checkout's git revision.
- Not written: `icuda quiesce`, `icuda smi`, `icuda install`.
- To call it from anywhere, link it into a directory already on your PATH, for example
  `ln -s "$PWD/icuda" ~/bin/icuda`. It finds the repository through the link.
- Tested with stubs (`test/icuda-cli-test.sh`) and run once on the card on 2026-11-29 (GA106, main `727bb9d`):
  `icuda doctor`; `icuda run` with `llama-simple` (25/25 layers offloaded, 32 tokens,
  the text begins "The capital of France is Paris"); `icuda sd` (the PNG is byte-identical to the earlier `sd-cli` run).
  `icuda serve` and `icuda bench` have not been run on the card through `icuda`.

## Why a daemon

iCuda is the successor to [macuda](https://github.com/suzuke/macuda). It is built around one rule macuda learned the
hard way: **while the card has bus mastering on, exactly one long-lived owner must be responsible for it.** If a session
ends with bus mastering still on, the card keeps writing into unmapped memory and macOS panics. The everyday mode is the
resident LaunchAgent in [launchd/README.md](launchd/README.md).

## More

- Install guide: [docs/install.md](docs/install.md) (Traditional Chinese: [docs/install.zh-TW.md](docs/install.zh-TW.md))
- Design (Traditional Chinese): [docs/design.zh-TW.md](docs/design.zh-TW.md)
- What is tested and what is not: [docs/support.md](docs/support.md)
- Roadmap: [docs/roadmap.md](docs/roadmap.md)

## Build from source

Follow the [install guide](docs/install.md). It lists the
prerequisites (Xcode Command Line Tools, Homebrew `llvm` and `cmake`, a Docker engine, the digest-pinned CUDA image).
Its build steps 4 and 5, from the repository root, are:

```sh
bash toolchain/setup.sh --with-tests   # CUDA headers and shim cubins from the local image, plus the test fixtures
nice -n 19 make -j2
```

`make test` and `make gate` need the fixtures that `--with-tests` builds. For an RTX 3060 the guide then builds the
sm_86 archives and the llama.cpp programs (step 8). [docs/build.md](docs/build.md) covers path overrides, reusing
locally built outputs and supplying optional fixtures.

## Layout

```
icudad      the card owner daemon: TinyGPU's only client, a protocol-transparent proxy for the driver
libicuda    the userspace NVIDIA driver (from macuda's libtinynv), C, no Python at run time
shim        libcudart / libcublas compatible layer, statically linked into the applications
icuda       thin CLI over the scripts: doctor, run, serve, sd, bench, version (quiesce, smi, install not written)
```

## Licence

The repository is MIT-licensed ([LICENSE](LICENSE)), with one exception: the optional tensor unlock module is
GPL-2.0-only ([LICENSES/GPL-2.0-only.txt](LICENSES/GPL-2.0-only.txt)). It is a port of
[physicsdolphin/nv-uefi-unlocker](https://github.com/physicsdolphin/nv-uefi-unlocker), and these four files carry
`SPDX-License-Identifier: GPL-2.0-only`:

- `libicuda/src/bringup/tensor_unlock.c`
- `libicuda/src/bringup/tensor_unlock.h`
- `libicuda/src/bringup/tensor_unlock_state.h`
- `libicuda/test/drv/test_tensor_unlock_state.c`

The default build leaves the module out, so its output contains no GPL code. A build with `TENSOR_UNLOCK=1` links
the module in; GPL-2.0's conditions apply when a binary from such a build is distributed, including offering its
source. Third-party notices, including the other upstream licences, are in [NOTICE](NOTICE).

## GA10x tensor unlock (optional)

The steps are in the install guide's "Tensor unlock" section: build `libicuda` in a separate output directory with
`nice -n 19 make -j2 B=build/tensor TENSOR_UNLOCK=1 libicuda`, copy `libicudart.a` and `libicublas.a` from
`build/sm86` into `build/tensor` (the shim is unaffected), and link the programs with `ICUDA_LIB_DIR="$PWD/build/tensor"`.
This reuses the existing,
hash-pinned GA102 `booter_load-570.144.bin`; its signed image and signatures are byte-identical to the 610.43.03
bundle previously used for the unlock (see [comparison](docs/research/booter-570-vs-610.md)). Set `TINYNV_FW_DIR` to
the regular firmware directory at runtime (`icuda run` does), then set
`TINYNV_TENSOR_UNLOCK=1` to enable the GA10x selector override, or `=0` to clear its enable bits. An unset or empty
variable leaves the selectors alone. A selector change requires a cold reset and a fresh firmware boot; the driver
keeps SEC2 DMA buffers until reset or confirmed bus-master quiesce. The path ran on an icuda hardware session on 2026-12-01 and reproduced
the speedup (see the audit). The default build still refuses `TINYNV_TENSOR_UNLOCK=1` before touching the
card.
