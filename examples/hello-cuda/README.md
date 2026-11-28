# Hello CUDA on iCuda

The smallest "write a `.cu`, build it, run it" example: two plain CUDA programs, compiled for the RTX 3060 (sm_86) and
run through iCuda on an NVIDIA eGPU connected via Thunderbolt.

- `hello.cu`: SAXPY (`y = a*x + y`) on 1M floats. It copies the inputs to the GPU, runs one kernel, copies the result back,
  checks every element on the host and prints `OK` or `FAIL`.
- `sm_map.cu`: renders the Mandelbrot set and also records which SM of the GPU computed each pixel, then writes two
  pictures: the usual Mandelbrot image and an "SM map" coloured by SM.

## Prerequisites

- An iCuda checkout with the CUDA headers and shim cubins prepared: `bash toolchain/setup.sh` (see
  [docs/build.md](../../docs/build.md), "Prepare the local CUDA inputs")
- GSP firmware in `build/firmware` (`toolchain/fetch-firmware.sh`)
- icudad running via LaunchAgent (the socket at `~/Library/Application Support/icuda/icudad.sock`)
- GPU connected and powered on
- Docker with the pinned CUDA image that `toolchain/setup.sh` prepares (the device code is compiled with nvcc in it,
  `--pull=never`)
- Homebrew LLVM at the version pinned in `toolchain/pins.env` (or `ICUDA_LLVM_PREFIX`)

No network is needed: the programs have no data files.

## Step 1: build

```sh
nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 \
  build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a
nice -n 19 bash examples/hello-cuda/build.sh
```

The `make` line builds iCuda's driver, cudart shim and cuBLAS shim for the card. `build.sh` compiles each `.cu` with
`toolchain/tinycc` (device code through nvcc in the pinned container, host code through clang) and links it against
those three libraries (plus LLVM's `libLLVMDemangle.a` and the macOS system libraries); no NVIDIA driver or NVIDIA CUDA
runtime is linked.

The binaries land in `build/cuda/sm_86/bin/` (`ICUDA_OUT` moves the `build/cuda` part): `hello_cuda` and `sm_map`.
Each carries the iCuda build it was linked with:

```sh
strings -a build/cuda/sm_86/bin/sm_map | grep '^icuda '
```

## Step 2: run

```sh
examples/hello-cuda/run.sh hello
examples/hello-cuda/run.sh sm-map [outdir]
```

`hello` prints the device name, the number of mismatching elements, and `OK` (exit 0) or `FAIL` (exit 1).

`sm-map` renders a 1024x1024 image of the Mandelbrot set, at most 1000 iterations per pixel, and writes
`mandelbrot.ppm` and `sm_map.ppm` into `outdir` (default: the current directory). Both are binary PPM (P6) files; convert
them to PNG with `sips -s format png sm_map.ppm --out sm_map.png`.

## What the output means

A GPU is built from streaming multiprocessors (SMs): independent processors, each running many threads at once. The RTX
3060 has 28. A CUDA program launches its work as a grid of blocks, and the hardware hands every block to one SM, which
runs that block from start to finish.

`sm_map.cu` launches one block per 16x16-pixel tile, and every thread reads the id of the SM it runs on (the `%smid`
register). So in `sm_map.ppm` each tile has a single colour: the colour of the SM that drew it. Its brightness follows the
iteration count, so the shape of the set stays visible, and points inside the set are black. The tile pattern shows how
the GPU spread the work over its SMs.

`sm_map` prints:

| Line | Meaning |
|---|---|
| `device:` | the device name the runtime reports |
| `multiProcessorCount:` | the SM count from `cudaGetDeviceProperties` |
| `distinct SM ids:` | how many different SM ids appeared in the image |
| `max SM id:` | the largest SM id seen (ids need not be contiguous, so this can be larger than the count minus one) |
| `pixels per SM` table | for each SM id seen, how many pixels and how many 16x16 tiles it computed |

If any pixel has no SM id (the kernel did not write it), `sm_map` says how many, still writes both files, and exits 1.
Every CUDA call is checked: on an error the program prints the call and the CUDA error string and exits 1.

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `ICUDA` | repo root | iCuda checkout path |
| `ICUDA_LIB_DIR` | `$ICUDA/build/sm86` | `build.sh`: directory with `libicudart.a`, `libicublas.a` and `libicuda.a` |
| `ICUDA_CUDA_HOME` | `$ICUDA_OUT/cuda-13` | `build.sh`: the CUDA header tree from `toolchain/setup.sh` |
| `ICUDA_OUT` | `$ICUDA/build/cuda` | `build.sh`: output root; binaries go to `$ICUDA_OUT/sm_86/bin` |
| `ICUDA_LLVM_PREFIX` | `brew --prefix llvm` | `build.sh`: LLVM install with `clang++` and `libLLVMDemangle.a` |
| `HELLO_BIN_DIR` | `$ICUDA/build/cuda/sm_86/bin` | `run.sh`: directory with the two binaries |
| `TINYNV_SOCKET` | `~/Library/Application Support/icuda/icudad.sock` | icudad socket path |
| `TINYNV_FW_DIR` | `$ICUDA/build/firmware` | Firmware image directory |
| `TINYGPU_APP` | `/Applications/TinyGPU.app/Contents/MacOS/TinyGPU` | TinyGPU binary the client may use to reach the card |

`build.sh` stops with a message if the CUDA headers, a library, the container image or LLVM is missing. `run.sh` stops
with a message if the binary, the output directory or the socket is missing.

## Reference results

Hardware: Mac15,9 (M3 Max) + RTX 3060 (GA106) + Razer Core X V2. Run on the card 2026-11-28 at iCuda a9110c2 (the
binaries carry `icuda a9110c24b787`), through the resident LaunchAgent, `hello_cuda` once and `sm_map` twice
(logs: `~/icuda-card-logs/icuda-hello/20261128-131159`, runs H1, S1 and S2). The binaries were started by the card-run
harness, not through `run.sh`: an empty environment with `TINYNV_SOCKET` and `TINYNV_FW_DIR` set (the firmware of
another checkout), `TINYGPU_APP` pointing at a path that does not exist, and no `nice`.

`hello_cuda`:

```
device: GA106 (sm_86)
saxpy n=1048576: 0 mismatches
OK
```

`sm_map`: `multiProcessorCount: 28`, `distinct SM ids: 28`, `max SM id: 27`. The 4096 tiles were spread over the 28
SMs unevenly, from 114 tiles (SM 23) to 189 tiles (SM 24); an even split would be 146. Each run took about 5 s of
wall time (not split into start-up and compute). Which SM gets which tile is up to the card, and it changes from run
to run: a second run (S2) gave a byte-identical `mandelbrot.ppm` and a different `sm_map.ppm`. Of the 3531 tiles that
are not entirely inside the set, 174 had the same SM in both runs (chance would give about 126), and every SM's tile
count differed (S2: 106 to 206).

![sm_map from run S1: each 16x16 tile is coloured by the SM that computed it](sm_map.png)

## Notes

- The programs are ordinary CUDA: `cudaMalloc`, `cudaMemcpy`, `cudaMemset`, a `<<<grid, block>>>` launch,
  `cudaDeviceSynchronize`. Nothing iCuda-specific appears in the source.
- The colouring and PPM writer are in `sm_map_ppm.h`, host-only code that can be compiled and tried without a GPU.
- Only sm_86 (RTX 3060) is built. Which SM runs which block is decided by the hardware at run time, so `sm_map.ppm`
  can differ from run to run; `mandelbrot.ppm` should not.
- `run.sh` runs at `nice 19`. The GPU boots cold on each invocation, adding a few seconds of startup.
