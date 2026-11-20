# shim/kernels

The runtime's own device code, embedded in `libicudart.a` as cubins (`shim/shim.mk`):

| file | what the runtime does with it |
|---|---|
| `copy1d.cu` | lent to the driver as its download kernel (`tinynv_set_download_kernel`; used under `TINYNV_DOWNLOAD_VIA_COMPUTE=1`) |
| `copy2d.cu` | device-to-device and strided copies (`cudaMemcpyAsync` D2D, `cudaMemcpy2DAsync`) as one launch |
| `keepalive.cu` | lent to the driver as its keep-alive kernel (`tinynv_set_keepalive_kernel`; used under `TINYNV_KEEPALIVE=1`) |

Origin: macuda `cuda-shim/libtinycudart/{copy1d,copy2d,keepalive}.cu` @ 4dfe821. Audit E/F row
"libtinycudart/copy1d.cu, copy2d.cu, keepalive.cu": keep.

The sources are byte-identical to macuda's, so their sha256s still match the source column of
`toolchain/cubins.manifest` (156471ca…, 6306266…, ff7cd434…), which is why their origin is recorded here and not in a
header comment. The cubins themselves are not in this tree: `shim/shim.mk` takes them from macuda's committed files
after `toolchain/verify-cubins.sh --arch all` has checked every hash, or from `ICUDA_CUBIN_DIR` (for example
`toolchain/build-cubins.sh` output).

The cuBLAS kernels are in `shim/cublas/gemm.cu` (fixed for audit M7, so its hash no longer matches the manifest's
source row; the committed cubins were built from the unfixed line, see `shim/docs/README.md`).
