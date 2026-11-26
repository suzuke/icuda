# llm.c on iCuda

Run Karpathy's [llm.c](https://github.com/karpathy/llm.c) FP32 CUDA programs (`test_gpt2_fp32.cu` and
`train_gpt2_fp32.cu`, GPT-2 124M) through iCuda on an NVIDIA eGPU connected via Thunderbolt.

## Prerequisites

- An iCuda checkout with the CUDA headers and shim cubins prepared: `bash toolchain/setup.sh` (see
  [docs/build.md](../../docs/build.md), "Prepare the local CUDA inputs")
- GSP firmware in `build/firmware` (`toolchain/fetch-firmware.sh`)
- icudad running via LaunchAgent (the socket at `~/Library/Application Support/icuda/icudad.sock`)
- GPU connected and powered on
- Network for the two downloads below (the llm.c clone and the starter pack); nothing else is fetched

## Step 1: fetch and build

```sh
toolchain/fetch-llmc.sh
nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 \
  build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a
ICUDA_LIB_DIR="$PWD/build/sm86" nice -n 19 toolchain/build-llmc.sh --arch sm_86
```

`fetch-llmc.sh` clones llm.c into `third_party/llm.c` at the commit pinned in `toolchain/pins.env`
(`f1e2ace651495b74ae22d45d1723443fd00ecd3a`).

The three libraries come from the `make` line: iCuda's own driver, cudart shim and cuBLAS shim, built for the card with
`SHIM_ARCH=sm_86` (docs/build.md, "llm.c (FP32 CUDA programs)"; the same libraries the llama.cpp pipeline links). Build
them from the checkout you run: the zeroed-`cudaMalloc` fix (see Notes) is in the library, so archives built before
commit `a8ed8a2` give NaN.

The binaries land in `build/cuda/sm_86/bin/` (`ICUDA_OUT` moves the `build/cuda` part):
`test_gpt2fp32cu` and `train_gpt2fp32cu`.

## Step 2: download the starter pack

The programs read their data from the working directory. `run.sh` changes into `LLMC_DATA` (default
`~/icuda-data/llmc`) first. These are the files and URLs of llm.c's `dev/download_starter_pack.sh` at the pinned commit,
minus `gpt2_124M_bf16.bin` and `hellaswag_val.bin`, which the FP32 programs do not read:

```sh
D="$HOME/icuda-data/llmc"
U=https://huggingface.co/datasets/karpathy/llmc-starter-pack/resolve/main
mkdir -p "$D/dev/data/tinyshakespeare"
curl -L -o "$D/gpt2_124M.bin"                                    "$U/gpt2_124M.bin?download=true"
curl -L -o "$D/gpt2_124M_debug_state.bin"                        "$U/gpt2_124M_debug_state.bin?download=true"
curl -L -o "$D/gpt2_tokenizer.bin"                               "$U/gpt2_tokenizer.bin?download=true"
curl -L -o "$D/dev/data/tinyshakespeare/tiny_shakespeare_train.bin" "$U/tiny_shakespeare_train.bin?download=true"
curl -L -o "$D/dev/data/tinyshakespeare/tiny_shakespeare_val.bin"   "$U/tiny_shakespeare_val.bin?download=true"
```

| File (under `$D`) | Bytes | sha256 |
|---|---|---|
| `gpt2_124M.bin` | 497904640 | `3da8b207584030bcdcd207cf7a99952e3421dce92da218b351071857511bf162` |
| `gpt2_124M_debug_state.bin` | 549369860 | `a80c4448eed47c561314a2189e62c49b2c7477c265fc2f15c8470d18401693d9` |
| `gpt2_tokenizer.bin` | 372108 | `6f3abc21e444e4e8300e225f4e03da48ea121cf17e30f67009b8dad7a66c2f13` |
| `dev/data/tinyshakespeare/tiny_shakespeare_train.bin` | 611544 | `8a70606be574040c26d225694f5f9759973b419852d22f7fe5c118e1b359dcc8` |
| `dev/data/tinyshakespeare/tiny_shakespeare_val.bin` | 66560 | `fe99db720dc7c83e694806d4e047a952909411da1daccde4ccc2e55f40882a62` |

The sizes and hashes are those of the copies used for the runs below. Check yours:

```sh
cd "$D" && shasum -a 256 gpt2_124M.bin gpt2_124M_debug_state.bin gpt2_tokenizer.bin dev/data/tinyshakespeare/*.bin
```

## Step 3: run

```sh
examples/llm-c/run.sh test
examples/llm-c/run.sh train
```

`test` runs `test_gpt2fp32cu`: it compares logits, loss, gradients and ten training steps with the reference state in
`gpt2_124M_debug_state.bin`. `train` runs `train_gpt2fp32cu` and forwards every argument to it (`-b` batch size, `-t`
sequence length, `-l` learning rate, `-v` and `-s` how often to evaluate and sample; `train_gpt2fp32cu` with a bad flag
prints them all). The trainer has no step-count flag: it makes one pass over the training file, so the number of steps is
tokens / (B x T). With no arguments that is B=4, T=1024, 74 steps.

```sh
examples/llm-c/run.sh train -b 4 -t 64 -v 100000 -s 100000
```

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `ICUDA` | repo root | iCuda checkout path |
| `LLMC_BIN_DIR` | `$ICUDA/build/cuda/sm_86/bin` | directory with the two binaries |
| `LLMC_DATA` | `~/icuda-data/llmc` | directory holding the starter pack; the programs run with it as working directory |
| `TINYNV_SOCKET` | `~/Library/Application Support/icuda/icudad.sock` | icudad socket path |
| `TINYNV_FW_DIR` | `$ICUDA/build/firmware` | Firmware image directory |
| `TINYGPU_APP` | `/Applications/TinyGPU.app/Contents/MacOS/TinyGPU` | TinyGPU binary the client may use to reach the card |

`run.sh` stops with a message if the binary, a data file or the socket is missing.

## Reference results

Hardware: Mac15,9 (M3 Max) + RTX 3060 (GA106) + Razer Core X V2, Thunderbolt 4 x4 gen3.

Run on 2026-11-26 through the resident LaunchAgent, iCuda `84bb384`, llm.c `f1e2ace6`
(source: `~/icuda-card-logs/icuda-llmc/20261126-180315/RESULT.md`, runs C1 to C3; the same test passed again on the
alloc-zero follow-up run, `~/icuda-card-logs/icuda-alloczero/20261126-200635`).

`run.sh test` (C1), 0 `nan`:

```
OK (LOGITS)
LOSS OK: 5.270009 5.270009
TENSOR OK
overall okay: 1
```

All ten `loss ok at step` lines appeared. `overall okay: 1` also passes on NaN, so check for NaN separately.

`run.sh train` (C2, default B=4 T=1024, 74 steps): train loss 4.287289 (step 1) to 3.382715 (step 74); validation loss
4.513896, 3.725090, 3.594746, 3.506678, 3.492392; median 1105.7 ms per step over steps 2-74, step 1 1242.2 ms.

`run.sh train -b 4 -t 64 -v 100000 -s 100000` (C3, 1192 steps): median 101.6 ms per step over steps 1-40, 101.9 ms over
steps 2-1192; validation loss 5.270385 to 3.946635.

CPU baseline: llm.c's `train_gpt2.c` on the Mac CPU (OpenMP through LLVM's libomp, thread count not recorded) took
1929 ms per step at B=4 T=64. Two caveats: the machine was loaded (load average 6 rising to 16 during the measurement),
and the runs are not the same training: `train_gpt2_fp32.cu` defaults to a learning rate of 3e-4 and `train_gpt2.c` to
1e-4, so step 1 matches (4.677808 against 4.677779) and later steps differ by up to 0.30.

## Notes

- Nothing in llm.c is modified. The only iCuda-side addition is the host compat header
  `toolchain/llmc-host-compat.h`, which the build force-includes.
- Only the FP32 programs are supported. The mixed-precision `train_gpt2.cu` needs cuBLASLt, NCCL and managed memory,
  which iCuda does not provide.
- llm.c relies on `cudaMalloc` returning zeroed memory. iCuda provides that since `a8ed8a2`; before it the programs gave
  NaN.
- `run.sh` runs at `nice 19`. The GPU boots cold on each invocation, adding a few seconds of startup.
