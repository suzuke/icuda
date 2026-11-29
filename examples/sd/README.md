# stable-diffusion.cpp (sd-cli) on iCuda

Generate an image with stable-diffusion.cpp's unmodified `sd-cli` on the NVIDIA card through iCuda.

## Prerequisites

- llama.cpp built through iCuda for the card, as in [docs/install.zh-TW.md](../../docs/install.zh-TW.md), section 8
  (the `build/sm86` libraries and `toolchain/pipeline.sh --arch sm_86`). sd-cli reuses that run's
  `libggml-cuda.a` and `ggml-backend-reg.cuda.o`: stable-diffusion.cpp is built against llama.cpp's ggml, with
  macuda's patch `toolchain/patches/stable-diffusion.cpp-upstream-ggml.patch` (5 files: precision-API renames, a
  replacement for the removed `ggml_diag_mask_inf`; fp8 weight files are refused and the int8 tensorwise and convrot
  paths abort, because those exist only in leejet's ggml fork).
- stable-diffusion.cpp at the pin, then built and linked (no Docker step):

  ```sh
  bash toolchain/fetch-sd.sh            # clone from GitHub (network), or
  bash toolchain/fetch-sd.sh --from /path/to/existing/stable-diffusion.cpp
  export ICUDA_LIB_DIR="$PWD/build/sm86"
  nice -n 19 bash toolchain/sd.sh --arch sm_86 --jobs 2
  ```

  This writes `build/cuda/sm_86/bin/sd-cli` (`ICUDA_OUT` moves `build/cuda`). Details: [docs/build.md](../../docs/build.md).
- A Stable Diffusion 1.5 checkpoint. No script fetches it; the default path is
  `models/sd/v1-5-pruned-emaonly.safetensors` (`MODEL` points elsewhere).
- icudad running, the card connected and powered on.

## Quick start

```sh
examples/sd/run.sh
```

It runs the settings of the card run below: 512x512, 4 steps, `euler`, `discrete` scheduler, cfg 7, seed 42,
`--rng cuda`, and writes `./sd-s42.png`. It refuses to overwrite an existing image.

| Variable | Default | Description |
|---|---|---|
| `ICUDA` | repo root | iCuda checkout path |
| `SD_CLI` | `$ICUDA/build/cuda/sm_86/bin/sd-cli` | sd-cli binary to run |
| `MODEL` | `$ICUDA/models/sd/v1-5-pruned-emaonly.safetensors` | checkpoint |
| `PROMPT` | `a photograph of an astronaut riding a horse` | prompt |
| `STEPS` | `4` | sampling steps |
| `SEED` | `42` | seed |
| `OUT` | `$PWD/sd-s<SEED>.png` | output image |
| `TINYNV_SOCKET` | `~/Library/Application Support/icuda/icudad.sock` | icudad socket path |
| `TINYNV_FW_DIR` | `$ICUDA/build/firmware` | firmware image directory |
| `TINYGPU_APP` | `/Applications/TinyGPU.app/Contents/MacOS/TinyGPU` | TinyGPU binary the client may use to reach the card |

Extra arguments go to `sd-cli` after the defaults (for example `-v`).

## On the card (2026-11-29)

One run each, on a loaded machine (load about 5). Binary build `icuda a2038a7143b3`, GA106 (sm_86),
SD 1.5 `v1-5-pruned-emaonly`, 512x512, 4 steps, euler/discrete, cfg 7, seed 42, `--rng cuda`.

| Run | Result |
|---|---|
| G1: CUDA graphs on, `TINYCUDART_TRACE=1` | rc 0; auto-fit put diffusion, text encoder and VAE on CUDA0; `7 captures recorded 1959 nodes`; generate_image 6.24 s (sampling 4.89 s); 0 error lines |
| G2: `GGML_CUDA_DISABLE_GRAPHS=1`, no trace | rc 0; generate_image 4.56 s (sampling 3.43 s) |

- The two PNGs are byte-identical (sha256 `8b9b61fbc0142cfc21732a987495541bac094cab2d41f17e892a53463e5ca0ba`).
- Against the CPU reference (the same settings with the unlinked CPU `sd-cli`): full-res PSNR 44.51 dB, 8x8-block
  PSNR 51.53 dB, `tools/sd-compare.py` PASS.
- The timings are single runs on a busy machine, not benchmarks. G1's include the trace output, so G1 against G2 does not
  show that graphs are slower.
- Logs: `~/icuda-card-logs/icuda-sd/20261129-163337/` (RULES.md, G1, G2).
- Only this was run. Not run: other models (SDXL, Flux, ...), other sizes, step counts, samplers, img2img, LoRA, sd-server.

## Comparing an image

```sh
python3 -I tools/sd-compare.py sd-s42.png              # not blank, not noise
python3 -I tools/sd-compare.py sd-s42.png cpu-ref.png  # and close to a reference
```

It passes when the image is not blank (luma standard deviation at least 10 and at least 256 colours), not noise
(mean neighbour difference at most 0.6 of the standard deviation) and, with a reference, the PSNR of 8x8-block averages
is at least 20 dB and the full-resolution PSNR at least 16 dB. An image of another seed scored about 11 dB on both; the
card image above scored 44.5 / 51.5 dB. The card and the CPU do not compute bit-identical results, so compare with this
script, not with a hash. A CPU reference comes from the unlinked `bin/sd-cli` of the CPU-only build tree
(`third_party/stable-diffusion.cpp/build-null/bin/sd-cli` by default), run with the same arguments and no socket; it took 78 s at 4 steps on the M3 Max with `-t 4`.
