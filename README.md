# iCuda

**Your CUDA programs, unmodified, on your Mac.**

iCuda runs CUDA programs on an NVIDIA card in a Thunderbolt enclosure attached to an Apple Silicon Mac. The program's
source is not changed: it is compiled with iCuda's toolchain and linked against iCuda's own userspace NVIDIA driver and
CUDA runtime. There is no NVIDIA driver for macOS involved.

## What runs today

On the one tested setup, a MacBook Pro (M3 Max) with an RTX 3060 in a Razer Core X V2
([docs/support.md](docs/support.md) has the full list and the evidence for each line):

- **llama.cpp**: `llama-simple`, `llama-bench` and `llama-server`. `llama-simple` produced the same bytes as the CPU
  reference, and llama.cpp's own `test-backend-ops` passes all 20588 cases its CUDA backend supports.
- **Karpathy's llm.c** (FP32): the unmodified `train_gpt2_fp32.cu` trains GPT-2 on the card, about 1.1 s per step, and
  its test matches the reference logits, loss and gradients. [examples/llm-c](examples/llm-c/README.md)
- Not ported yet: stable-diffusion.cpp, whisper.cpp. Not planned for now: PyTorch.

## What to expect

- **Reading a long prompt is where the card helps.** With a 7B model, prompt processing on the card was about 3 to 5
  times the Mac's own GPU (Metal), at 2048 to 16384 tokens. Measured on a busy machine, not side by side on a quiet
  one. [docs/bench-results.md](docs/bench-results.md)
- **Do not expect faster text generation.** The card decodes that model at about 66 tokens per second on a quiet
  machine; there is no quiet-machine Metal figure to set against it yet, so no claim is made either way.
- **Killing a program does not take the Mac down.** A daemon, `icudad`, owns the card. When a client was killed with
  SIGKILL in the middle of decoding, `icudad` turned the card's bus mastering off and nothing panicked; a 90-minute
  soak ran 846 clients back to back with no kernel fault line. [docs/roadmap.md](docs/roadmap.md)
- **Limits.** Pre-alpha. One client at a time. One tested Mac, one tested card. It reaches the card through
  [TinyGPU](https://github.com/tinygrad/tinygpu_releases), tinygrad's signed DriverKit extension, which has to be
  installed; the transport is built so that an own DriverKit extension can replace it.

Start with the [llama-bench example](examples/llama-bench/README.md).

## Why a daemon

iCuda is the successor to [macuda](https://github.com/suzuke/macuda). macuda proved the stack; iCuda redesigns it around
one rule macuda learned the hard way: **while the card has bus mastering on, exactly one long-lived owner must be
responsible for it.** When a TinyGPU session ends with bus mastering still on, the card keeps doing DMA into unmapped
memory and macOS panics in `AppleT8110DART`. The recommended everyday mode is the resident LaunchAgent described in
[launchd/README.md](launchd/README.md); card fault tests temporarily use a standalone server instead.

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
