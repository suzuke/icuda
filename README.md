# iCuda

**Your CUDA programs, unmodified, on your Mac.**

![A Mandelbrot set computed on the card; each tile is coloured by the GPU core group that computed it](examples/hello-cuda/sm_map.png)

- An NVIDIA card in a Thunderbolt box, plugged into an Apple Silicon Mac.
- Your CUDA source code is not changed.
- No NVIDIA driver for macOS is needed. iCuda brings its own.

## Does it work?

| Program | Status |
|---|---|
| llama.cpp | Runs. Same output bytes as the CPU. Its own test suite passes all 20588 cases the CUDA backend supports. |
| Karpathy's llm.c | Runs. Trains GPT-2 from the unmodified source. [Example](examples/llm-c/README.md) |
| Your own `.cu` file | Runs. A 40-line example and the picture above: [hello-cuda](examples/hello-cuda/README.md) |
| stable-diffusion.cpp, whisper.cpp | Not ported yet. |
| PyTorch | Not planned for now. |

## Is it fast?

Reading a long prompt: **about 3 to 5 times faster than the Mac's own GPU.**

| Prompt length (7B model) | RTX 3060 through iCuda | M3 Max (Metal) |
|---|---|---|
| 2,048 tokens | about 2,300 tokens/s | 470 to 800 tokens/s |
| 8,192 tokens | about 2,000 tokens/s | 410 to 610 tokens/s |
| 16,384 tokens | about 1,700 tokens/s | 310 to 400 tokens/s |

- Measured on a busy machine, so treat it as a range. [Details](docs/bench-results.md)
- Generating text: no fair comparison yet. Do not expect it to be faster.

## Is it safe?

- A small daemon, `icudad`, owns the card.
- Kill a program with `kill -9` in the middle of its work: the Mac does not panic.
- 90-minute soak: 846 runs back to back, 0 kernel faults. [Details](docs/roadmap.md)

## Limits

- Pre-alpha.
- One program at a time.
- Tested on one Mac (M3 Max) and one card (RTX 3060). [Support matrix](docs/support.md)
- Needs [TinyGPU](https://github.com/tinygrad/tinygpu_releases), tinygrad's signed driver extension.

## Try it

1. Install: [guide (Traditional Chinese)](docs/install.zh-TW.md)
2. Smallest example: [hello-cuda](examples/hello-cuda/README.md)
3. A real model: [llama-bench](examples/llama-bench/README.md)

## Why a daemon

iCuda is the successor to [macuda](https://github.com/suzuke/macuda). It is built around one rule macuda learned the
hard way: **while the card has bus mastering on, exactly one long-lived owner must be responsible for it.** If a session
ends with bus mastering still on, the card keeps writing into unmapped memory and macOS panics. The everyday mode is the
resident LaunchAgent in [launchd/README.md](launchd/README.md).

## More

- Install guide (Traditional Chinese): [docs/install.zh-TW.md](docs/install.zh-TW.md)
- Design (Traditional Chinese): [docs/design.zh-TW.md](docs/design.zh-TW.md)
- What is tested and what is not: [docs/support.md](docs/support.md)
- Roadmap: [docs/roadmap.md](docs/roadmap.md)

## Build from source

From the repository root, use the local digest-pinned CUDA image to prepare the headers and shim cubins:

```sh
bash toolchain/setup.sh
nice -n 19 make -j2
```

Before running `make test`, also run `bash toolchain/setup.sh --with-tests`. The build guide covers reusing
locally built outputs and supplying optional fixtures. [Build guide](docs/build.md)

## Layout

```
icudad      the card owner daemon: TinyGPU's only client, a protocol-transparent proxy for the driver
libicuda    the userspace NVIDIA driver (from macuda's libtinynv), C, no Python at run time
shim        libcudart / libcublas compatible layer, statically linked into the applications
icuda       one CLI (doctor, run, serve, quiesce, smi, install): not written yet
```

Licence: MIT for the default build. The optional tensor unlock module is GPL-2.0-only; see [NOTICE](NOTICE).

## GA10x tensor unlock (optional)

Build in a separate output directory with `make B=build/tensor TENSOR_UNLOCK=1 libicuda`. This reuses the existing,
hash-pinned GA102 `booter_load-570.144.bin`; its signed image and signatures are byte-identical to the 610.43.03
bundle previously used for the unlock (see [comparison](docs/research/booter-570-vs-610.md)). Set `TINYNV_FW_DIR` to
the regular firmware directory at runtime, then set
`TINYNV_TENSOR_UNLOCK=1` to enable the GA10x selector override, or `=0` to clear its enable bits. An unset or empty
variable leaves the selectors alone. A selector change requires a cold reset and a fresh firmware boot; the driver
keeps SEC2 DMA buffers until reset or confirmed bus-master quiesce. This path has offline checks but has not been
verified on an icuda hardware session. The default build still refuses `TINYNV_TENSOR_UNLOCK=1` before touching the
card.
