# GemmEx type combinations

`cublasGemmEx`, `cublasGemmStridedBatchedEx` and `cublasGemmBatchedEx` accept the combinations below and refuse every
other one with `CUBLAS_STATUS_NOT_SUPPORTED`, logged once (`type_contract` in `shim/cublas/cublas.c`).

Source: the cuBLAS Library documentation, section "cublasGemmEx", table of supported combinations (compute type, scale
type, Atype/Btype, Ctype), which the batched forms share. This shim keeps the rows whose types it has kernels for (f32,
f16, bf16; every kernel accumulates in f32). Nothing outside the table is accepted, and nothing in it was guessed: a row
I could not place in the table would be refused.

| Compute type | Scale type (alpha, beta) | A, B | C |
|---|---|---|---|
| `CUBLAS_COMPUTE_16F`, `CUBLAS_COMPUTE_16F_PEDANTIC` | f16 | f16 | f16 |
| `CUBLAS_COMPUTE_32F`, `CUBLAS_COMPUTE_32F_PEDANTIC` | f32 | f16 | f16 or f32 |
| `CUBLAS_COMPUTE_32F`, `CUBLAS_COMPUTE_32F_PEDANTIC` | f32 | bf16 | bf16 or f32 |
| `CUBLAS_COMPUTE_32F`, `CUBLAS_COMPUTE_32F_PEDANTIC` | f32 | f32 | f32 |
| `CUBLAS_COMPUTE_32F_FAST_16F`, `_FAST_16BF`, `_FAST_TF32` | f32 | f32 | f32 |

Refused although cuBLAS documents them, for want of kernels: int8 inputs (`COMPUTE_32I`, and `COMPUTE_32F` with 8-bit A/B
into f32 C), complex types, `COMPUTE_64F`. Refused because cuBLAS does not document them: A and B of different types, an
f32 product into an f16 or bf16 C, and f16 into bf16 or bf16 into f16.

What llama.cpp's ggml-cuda passes (`ggml/src/ggml-cuda/ggml-cuda.cu` batched path and `batched_mul_mat_traits`,
`conv2d.cu`, `conv3d.cu`, `ssm-scan.cu`), all accepted:

| Caller | A, B | C | Compute type |
|---|---|---|---|
| f32 matmul, ssm-scan | f32 | f32 | `COMPUTE_32F` |
| f16 matmul | f16 | f16 | `COMPUTE_16F` |
| f16 matmul preferring f32 output; conv2d, conv3d | f16 | f32 | `COMPUTE_32F` |
| bf16 matmul | bf16 | bf16 | `COMPUTE_32F` |
| bf16 matmul preferring f32 output (NVIDIA) | bf16 | f32 | `COMPUTE_32F` |
