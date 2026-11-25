# iCuda

**Run CUDA on Apple Silicon with an NVIDIA eGPU.**

iCuda runs unmodified CUDA programs on an NVIDIA card in a Thunderbolt enclosure attached to an Apple Silicon Mac.
llama.cpp (`llama-simple`, `llama-bench`) is what has run on the card so far ([docs/support.md](docs/support.md));
stable-diffusion.cpp is not ported yet. It talks to the card through [TinyGPU](https://github.com/tinygrad/tinygpu_releases),
tinygrad's signed DriverKit extension, for now; the transport is built so that an own DriverKit extension can replace it.

It is the successor to [macuda](https://github.com/suzuke/macuda). macuda proved the stack; iCuda redesigns it around
one rule macuda learned the hard way: **while the card has bus mastering on, exactly one long-lived owner must be
responsible for it.** When a TinyGPU session ends with bus mastering still on, the card keeps doing DMA into unmapped
memory and macOS panics in `AppleT8110DART`.

Status: pre-alpha, but card-validated with iCuda's own client on 2026-11-24. `llama-simple` produced the same bytes as
the CPU reference, and the `icudad` instance started by `kill-client.sh` against a standalone TinyGPU server
cleared bus mastering after a SIGKILL during decode. `llama-bench` was within
measurement noise of the optional macuda comparison: tg128 298.4±6.4 versus 297.0±6.9 t/s, pp256 16172±458 versus
15859±602 t/s. The recommended everyday mode is the resident LaunchAgent described in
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
