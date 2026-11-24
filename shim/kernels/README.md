# shim/kernels

The runtime's own device code, embedded in `libicudart.a` as cubins (`shim/shim.mk`):

| file | what the runtime does with it |
|---|---|
| `copy1d.cu` | lent to the driver as its download kernel (`tinynv_set_download_kernel`; used under `TINYNV_DOWNLOAD_VIA_COMPUTE=1`) |
| `copy2d.cu` | device-to-device and strided copies (`cudaMemcpyAsync` D2D, `cudaMemcpy2DAsync`) as one launch |
| `keepalive.cu` | lent to the driver as its keep-alive kernel (`tinynv_set_keepalive_kernel`; used under `TINYNV_KEEPALIVE=1`) |

Origin: macuda `cuda-shim/libtinycudart/{copy1d,copy2d,keepalive}.cu` @ 4dfe821. Audit E/F row
"libtinycudart/copy1d.cu, copy2d.cu, keepalive.cu": keep.

The sources are byte-identical to macuda's, so their sha256s are those in the source column of
`toolchain/cubins.manifest` (156471ca…, 6306266…, ff7cd434…), which is why their origin is recorded here and not in a
header comment. Build their cubins (`<name>.sm_86.cubin`, `<name>.sm_120.cubin`) locally with
`toolchain/build-cubins.sh --install` in the digest-pinned image. They reproduce macuda's original binaries.
`shim/shim.mk` embeds them after `toolchain/verify-cubins.sh --arch all` has checked every hash.

The same command builds the cuBLAS kernels from `shim/cublas/gemm.cu` (fixed for audit M7). See
`toolchain/cubins.manifest` for all output hashes.
