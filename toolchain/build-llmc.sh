#!/bin/bash
# New file (no macuda origin).
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { echo 'usage: toolchain/build-llmc.sh --arch sm_86|sm_89|sm_120a|multi [--llmc DIR] [--dry-run]  (env: ICUDA_LIB_DIR required; ICUDA_OUT, ICUDA_CUDA_HOME)'; }
arch=${ICUDA_ARCH:-} llmc=$ICB_ROOT/third_party/llm.c dry=()
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1; dry=(--dry-run);;
    --arch) arch=${2:?--arch needs a value}; shift;;
    --llmc) llmc=${2:?--llmc needs a directory}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
export ICB_DRY
icb_not_root
icb_arch "$arch"
case "$llmc" in /*) ;; *) llmc=$(cd "$llmc" 2>/dev/null && pwd -P) || icb_die "no directory $llmc";; esac
: "${ICUDA_LIB_DIR:?set ICUDA_LIB_DIR to the directory with libicudart.a, libicublas.a and libicuda.a}"
icb_image; icb_runtime; icb_check_image
icb_llvm
icb_out
CUDA_HOME=${ICUDA_CUDA_HOME:-$ICB_OUT/cuda-13}
OUT=$ICB_OUT/$ICB_ARCH OBJ=$ICB_OUT/$ICB_ARCH/obj FAT=$ICB_OUT/$ICB_ARCH/fatbin BIN=$ICB_OUT/$ICB_ARCH/bin
libs=("$ICUDA_LIB_DIR/libicudart.a" "$ICUDA_LIB_DIR/libicublas.a" "$ICUDA_LIB_DIR/libicuda.a" "$ICB_LLVM/lib/libLLVMDemangle.a")

if [ "$ICB_DRY" != 1 ]; then
  [ -d "$llmc/.git" ] || icb_die "no llm.c checkout at $llmc (toolchain/fetch-llmc.sh)"
  head=$(git -C "$llmc" rev-parse HEAD)
  [ "$head" = "$ICUDA_LLMC_COMMIT" ] || icb_die "$llmc is at $head, not the pinned $ICUDA_LLMC_COMMIT"
  [ -z "$(git -C "$llmc" status --porcelain --untracked-files=no)" ] || icb_die "$llmc has local edits; llm.c is built unmodified"
  [ -f "$CUDA_HOME/include/cublas_v2.h" ] || icb_die "no CUDA headers in $CUDA_HOME: run toolchain/fetch-cuda-headers.sh first"
  for f in "${libs[@]}"; do [ -f "$f" ] || icb_die "missing link input $f"; done
  icb_rm_rf "$OBJ"; icb_rm_rf "$FAT"
  mkdir -p "$OBJ" "$FAT" "$BIN"
  sysroot=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}
else
  sysroot='<sdk.sh>'
fi

export ICUDA_GGML_DIR=$llmc ICUDA_TINYCC_ARCH=$ICB_TINYCC_ARCH ICUDA_FATBIN_DIR=$FAT ICUDA_CUDA_HOME=$CUDA_HOME
export ICUDA_COMPAT_H=$ICB_DIR/llmc-host-compat.h ICUDA_IMAGE_CHECKED=1 ICUDA_SYSROOT=$sysroot
if [ "$ICB_DRY" = 1 ]; then export ICUDA_LLVM_PREFIX=${ICUDA_LLVM_PREFIX:-}; else export ICUDA_LLVM_PREFIX=$ICB_LLVM; fi
nm=$ICB_LLVM/bin/llvm-nm
for t in test_gpt2_fp32 train_gpt2_fp32; do
  icb_log "compiling $t.cu for $ICB_TINYCC_ARCH"
  "$ICB_DIR/tinycc" ${dry[@]+"${dry[@]}"} "$llmc/$t.cu" -o "$OBJ/$t.o" "-I$llmc"
  exe=$BIN/${t/_fp32/fp32cu}
  if [ "$ICB_DRY" = 1 ]; then
    echo "+ $(icb_quote "$ICB_LLVM/bin/clang++" -isysroot "$sysroot" "$OBJ/$t.o" "${libs[@]}" -lc++ -lpthread -o "$exe")"
    continue
  fi
  need=$("$nm" -u "$OBJ/$t.o" | awk '{print $NF}' | grep -E '^_(cuda|cublas|__cuda)[A-Za-z_]' | sort -u)
  have=$("$nm" --defined-only "${libs[0]}" "${libs[1]}" 2>/dev/null | awk '$2 ~ /^[TD]$/ {print $3}' | sort -u)
  missing=$(comm -13 <(printf '%s\n' "$have") <(printf '%s\n' "$need") | sed '/^$/d')
  [ -z "$missing" ] || icb_die "the shim does not define symbols $t.o needs:
$(printf '%s\n' "$missing" | sed 's/^/  /')"
  icb_log "coverage: all $(printf '%s\n' "$need" | sed '/^$/d' | wc -l | tr -d ' ') cuda*/cublas* symbols $t.o needs are defined by the shim"
  tmp=$(mktemp "$exe.tmp.XXXXXX")
  "$ICB_LLVM/bin/clang++" -isysroot "$sysroot" "$OBJ/$t.o" "${libs[@]}" -lc++ -lpthread -o "$tmp" || { rm -f -- "$tmp"; icb_die "link of $t failed"; }
  bad=$(otool -L "$tmp" | tail -n +2 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/)' || true)
  [ -z "$bad" ] || { rm -f -- "$tmp"; icb_die "$t links non-system dylibs: $bad"; }
  mv -f "$tmp" "$exe"
  icb_log "linked $exe ($(stat -f%z "$exe") bytes)"
done
[ "$ICB_DRY" = 1 ] && exit 0
{ icb_build_info | sed '/^llama.cpp /d'; printf 'llm.c %s\n' "$ICUDA_LLMC_COMMIT"; printf 'libs %s\n' "$ICUDA_LIB_DIR"; } > "$OUT/build-info.txt"
( cd "$FAT" && for f in *.fatbin; do printf '%s  %s\n' "$(icb_sha256 "$f")" "$f"; done ) > "$OUT/fatbins.sha256"
icb_log "done: $BIN (build-info.txt, fatbins.sha256 in $OUT)"
