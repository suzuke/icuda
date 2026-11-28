#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/../.." && pwd -P)
nvcc_too=0; [ "${1:-}" = --nvcc ] && nvcc_too=1
T=$(mktemp -d "/private/tmp/clock-t-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; fi; }
mkdir -p "$T/src" "$T/fat"
printf '#include <time.h>\n#include <stdint.h>\n__global__ void k_clock(clock_t *p, clock_t v) { *p = v; }\n' > "$T/src/names.cu"
printf '#include <time.h>\n#include <stdint.h>\n__global__ void k(clock_t *p) { *p = 1; }\n__global__ void k(uint64_t *p) { *p = 2; }\n' > "$T/src/overload.cu"
E=(env -i HOME="$HOME" PATH="/usr/bin:/bin:${PATH}" ICUDA_GGML_DIR="$T/src" ICUDA_TINYCC_ARCH=sm_86 ICUDA_FATBIN_DIR="$T/fat")

"${E[@]}" ICUDA_CUDA_HOME=/none ICUDA_IMAGE_CHECKED=1 CONTAINER_RUNTIME=docker bash "$R/toolchain/tinycc" --dry-run "$T/src/names.cu" -o "$T/names.o" > "$T/dry" 2>&1; rc=$?
nv=$(grep -m1 ' --entrypoint /usr/local/cuda/bin/nvcc ' "$T/dry")
check '[ "$rc" = 0 ] && [ -n "$nv" ]' "the dry run prints the nvcc command (rc $rc)"
check 'case "$nv" in *" -v $R/toolchain/device-include:/icuda-include:ro "*) true;; *) false;; esac' "nvcc gets toolchain/device-include, read-only"
check 'case "$nv" in *" --expt-relaxed-constexpr -I/icuda-include "*) true;; *) false;; esac' "nvcc searches it before every other include directory"
check 'grep -qx "typedef unsigned long int clock_t;" "$R/toolchain/device-include/bits/types/clock_t.h"' "it defines clock_t as unsigned long"
check '! grep -q "icuda-include" <(grep -v " --entrypoint " "$T/dry")' "the host compile does not see it"

if [ "$nvcc_too" = 1 ]; then
  : "${ICUDA_CUDA_HOME:?--nvcc needs ICUDA_CUDA_HOME}"
  llvm=${ICUDA_LLVM_PREFIX:-$(brew --prefix llvm)}
  "${E[@]}" ICUDA_CUDA_HOME="$ICUDA_CUDA_HOME" ICUDA_LLVM_PREFIX="$llvm" DOCKER_CONTEXT="${DOCKER_CONTEXT:-}" \
    nice -n 19 bash "$R/toolchain/tinycc" "$T/src/names.cu" -o "$T/names.o" > "$T/names.log" 2>&1; rc=$?
  check '[ "$rc" = 0 ]' "the clock_t probe builds (rc $rc: $(tail -2 "$T/names.log" | tr '\n' ' '))"
  dev=$(strings -a "$T/fat/names.fatbin" 2>/dev/null | sed -n 's/^\.text\.//p' | sort -u | tr '\n' ' ')
  "$llvm/bin/llvm-objcopy" --dump-section __TEXT,__cstring="$T/cs" "$T/names.o" /dev/null 2>/dev/null
  host=$(tr '\0' '\n' < "$T/cs" 2>/dev/null | grep '^_Z' | sort -u | tr '\n' ' ')
  check '[ "$dev" = "_Z7k_clockPmm " ] && [ "$host" = "$dev" ]' "a clock_t kernel has one name on both sides (device: $dev host: $host)"
  "${E[@]}" ICUDA_CUDA_HOME="$ICUDA_CUDA_HOME" ICUDA_LLVM_PREFIX="$llvm" DOCKER_CONTEXT="${DOCKER_CONTEXT:-}" \
    nice -n 19 bash "$R/toolchain/tinycc" "$T/src/overload.cu" -o "$T/overload.o" > "$T/overload.log" 2>&1; rc=$?
  check '[ "$rc" != 0 ] && grep -q "function \"k\" has already been defined" "$T/overload.log" && [ ! -f "$T/overload.o" ]' \
    "overloads k(clock_t *) and k(uint64_t *) fail in the device compile (rc $rc)"
fi
echo "clock-t-test: $n checks run, $f failed"
[ "$f" = 0 ]
