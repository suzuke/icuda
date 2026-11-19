# iCuda

**Run CUDA on Apple Silicon with an NVIDIA eGPU.**

iCuda runs unmodified CUDA programs (llama.cpp, stable-diffusion.cpp) on an NVIDIA card in a Thunderbolt enclosure
attached to an Apple Silicon Mac. It talks to the card through [TinyGPU](https://github.com/tinygrad/tinygpu_releases),
tinygrad's signed DriverKit extension, for now; the transport is built so that an own DriverKit extension can replace it.

It is the successor to [macuda](https://github.com/suzuke/macuda). macuda proved the stack; iCuda redesigns it around
one rule macuda learned the hard way: **while the card has bus mastering on, exactly one long-lived owner must be
responsible for it.** When a TinyGPU session ends with bus mastering still on, the card keeps doing DMA into unmapped
memory and macOS panics in `AppleT8110DART`.

Status: design stage. Nothing here drives a card yet; use macuda for that.

- Design (Traditional Chinese): [docs/design.zh-TW.md](docs/design.zh-TW.md)
- Roadmap: [docs/roadmap.md](docs/roadmap.md)

## Layout (planned)

```
icudad      the card owner daemon: TinyGPU's only client, a protocol-transparent proxy for the driver
libicuda    the userspace NVIDIA driver (from macuda's libtinynv), C, no Python at run time
shim        libcudart / libcublas compatible layer, statically linked into the applications
icuda       one CLI: doctor, run, serve, quiesce, smi, install
```

Licence: MIT. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
