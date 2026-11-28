#!/bin/bash
# New file (no macuda origin).
set -euo pipefail
ICUDA=${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd -P)}
. "$ICUDA/toolchain/lib.sh"

[ $# -eq 0 ] || { echo 'usage: examples/hello-cuda/build.sh  (env: ICUDA, ICUDA_LIB_DIR, ICUDA_CUDA_HOME, ICUDA_OUT, ICUDA_LLVM_PREFIX)' >&2; exit 2; }
icb_not_root
icb_arch sm_86
SRC=$ICUDA/examples/hello-cuda
LIBDIR=${ICUDA_LIB_DIR:-$ICUDA/build/sm86}
CUDA_HOME=${ICUDA_CUDA_HOME:-$ICUDA/build/cuda/cuda-13}
icb_out
BIN=$ICB_OUT/$ICB_ARCH/bin WORK=$ICB_OUT/$ICB_ARCH/hello-cuda
libs=("$LIBDIR/libicudart.a" "$LIBDIR/libicublas.a" "$LIBDIR/libicuda.a")

[ -f "$CUDA_HOME/include/cuda_runtime.h" ] || icb_die "no CUDA headers in $CUDA_HOME: run toolchain/setup.sh (or set ICUDA_CUDA_HOME)"
for f in "${libs[@]}"; do
  [ -f "$f" ] || icb_die "missing $f: build it with  nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a  (or set ICUDA_LIB_DIR)"
done
icb_image; icb_runtime; icb_check_image
icb_llvm
libs+=("$ICB_LLVM/lib/libLLVMDemangle.a")
[ -f "${libs[3]}" ] || icb_die "missing ${libs[3]} in the LLVM install at $ICB_LLVM"
sysroot=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}

icb_rm_rf "$WORK"
mkdir -p "$WORK/obj" "$WORK/fatbin" "$BIN"
export ICUDA_GGML_DIR=$SRC ICUDA_TINYCC_ARCH=$ICB_TINYCC_ARCH ICUDA_FATBIN_DIR=$WORK/fatbin ICUDA_CUDA_HOME=$CUDA_HOME
export ICUDA_IMAGE_CHECKED=1 ICUDA_SYSROOT=$sysroot ICUDA_LLVM_PREFIX=$ICB_LLVM
for t in hello:hello_cuda sm_map:sm_map; do
  src=${t%%:*} exe=$BIN/${t#*:}
  icb_log "compiling $src.cu for $ICB_TINYCC_ARCH"
  "$ICB_DIR/tinycc" "$SRC/$src.cu" -o "$WORK/obj/$src.o" "-I$SRC"
  tmp=$(mktemp "$exe.tmp.XXXXXX")
  "$ICB_LLVM/bin/clang++" -isysroot "$sysroot" "$WORK/obj/$src.o" "${libs[@]}" -lc++ -lpthread -o "$tmp" || { rm -f -- "$tmp"; icb_die "link of $src failed"; }
  bad=$(otool -L "$tmp" | tail -n +2 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/)' || true)
  [ -z "$bad" ] || { rm -f -- "$tmp"; icb_die "$src links non-system dylibs: $bad"; }
  mv -f "$tmp" "$exe"
  id=$(strings -a "$exe" | grep '^icuda ' || true)
  icb_log "linked $exe (${id:-no icuda build id})"
done
icb_log "done: $BIN/hello_cuda $BIN/sm_map"
