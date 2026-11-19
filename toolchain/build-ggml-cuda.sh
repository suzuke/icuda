#!/bin/bash
# toolchain/build-ggml-cuda.sh - compile all of ggml's CUDA backend (top-level TUs and template-instances) through tinycc
# and archive it as <out>/<arch>/libggml-cuda.a, with a sha256 list of every fatbin it embedded.
# Origin: macuda cuda-shim/build/build-ggml-cuda.sh @ 4dfe821. Audit E/F row "build/build-ggml-cuda.sh": fix (M17, L20).
# Changes:
#   M17  the archive is written only when EVERY TU compiled and the object set is complete; a partial build exits 1
#        and leaves the previous archive untouched (macuda archived the partial set and repointed libggml-cuda.a)
#   L20  set -euo pipefail; the TU list is find -print0 | xargs -0 (no `ls | xargs`); llvm-ar from ICUDA_LLVM_PREFIX;
#        ARCH matched exactly and rm -rf only on checked directories inside the output tree (lib.sh icb_rm_rf)
#   one archive per ARCH in its own directory, so no libggml-cuda.a symlink to repoint; DEFS_EXTRA tokens validated
#   the llama.cpp tree must be at the pinned commit with no local edits (L19), the image pinned and present (H6)
#
# Usage: build-ggml-cuda.sh --arch sm_86|sm_89|sm_120a|multi --llama <llama.cpp dir> [--jobs N] [--only "tu ..."] [--dry-run]
#   --only   rebuild these TU basenames into the existing object set (the archive is still written only when the set
#            is complete)
# Environment: ICUDA_COMPAT_H (required; see docs/build.md), ICUDA_DEFS_EXTRA (more -D macros), ICUDA_OUT, and the
# knobs in lib.sh. Needs toolchain/fetch-cuda-headers.sh to have run first.
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; }
arch=${ICUDA_ARCH:-} llama="" jobs=8 only=""
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1;;
    --arch) arch=${2:?--arch needs a value}; shift;;
    --llama) llama=${2:?--llama needs a directory}; shift;;
    --jobs) jobs=${2:?--jobs needs a number}; shift;;
    --only) only=${2:?--only needs TU names}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
export ICB_DRY
icb_not_root
icb_arch "$arch"
case "$jobs" in ''|*[!0-9]*|0) icb_die "--jobs must be a positive integer";; esac
[ -n "$llama" ] || icb_die "--llama <llama.cpp checkout> is required"
case "$llama" in /*) ;; *) llama=$(cd "$llama" 2>/dev/null && pwd -P) || icb_die "no directory $llama";; esac
: "${ICUDA_COMPAT_H:?set ICUDA_COMPAT_H to the classic-launch-ABI header (docs/build.md)}"
[ "$ICB_DRY" = 1 ] || [ -f "$ICUDA_COMPAT_H" ] || icb_die "ICUDA_COMPAT_H=$ICUDA_COMPAT_H does not exist"

icb_image; icb_runtime; icb_check_image
icb_check_llama "$llama"
icb_llvm
icb_out
G=$llama/ggml
OUT=$ICB_OUT/$ICB_ARCH OBJ=$ICB_OUT/$ICB_ARCH/obj LOGD=$ICB_OUT/$ICB_ARCH/logs FAT=$ICB_OUT/$ICB_ARCH/fatbin
CUDA_HOME=$ICB_OUT/cuda-13
[ "$ICB_DRY" = 1 ] || [ -f "$CUDA_HOME/include/cublas_v2.h" ] || icb_die "no CUDA headers in $CUDA_HOME: run toolchain/fetch-cuda-headers.sh first"

# the macro set: macuda's final configuration (MMQ, no VMM, graphs on) and every flash-attention K/V pair
defs=(-DGGML_CUDA_FORCE_MMQ -DGGML_CUDA_NO_VMM -DGGML_CUDA_USE_GRAPHS -DNDEBUG)
read -r -a extras <<< "${ICUDA_DEFS_EXTRA:-}"   # read -a: split on blanks, never globbed
for d in ${extras[@]+"${extras[@]}"}; do
  case "$d" in -D[A-Za-z_]*) ;; *) icb_die "ICUDA_DEFS_EXTRA: '$d' is not a -D macro";; esac
  case "${d#-D}" in *[!A-Za-z0-9_=.]*) icb_die "ICUDA_DEFS_EXTRA: '$d' has characters outside [A-Za-z0-9_=.]";; esac
  defs+=("$d")
done
for k in F16 Q4_0 Q4_1 Q5_0 Q5_1 Q8_0 BF16 F8_E4M3; do for v in F16 Q4_0 Q4_1 Q5_0 Q5_1 Q8_0 BF16 F8_E4M3; do
  defs+=("-DGGML_CUDA_FA_${k}_${v}=1"); done; done

if [ "$ICB_DRY" = 1 ]; then
  echo "+ plan: $ICB_ARCH (nvcc $ICB_TINYCC_ARCH), $jobs jobs, every TU of $G/src/ggml-cuda{,/template-instances}/*.cu"
  echo "+ objects $OBJ, logs $LOGD, fatbins $FAT, headers $CUDA_HOME"
  echo "+ macros: ${#defs[@]} (${defs[*]:0:4} ... -DGGML_CUDA_FA_*_*=1)"
  echo "+ per TU (shown for ggml-cuda.cu):"
  ICUDA_GGML_DIR=$G ICUDA_TINYCC_ARCH=$ICB_TINYCC_ARCH ICUDA_FATBIN_DIR=$FAT ICUDA_CUDA_HOME=$CUDA_HOME \
    ICUDA_IMAGE_CHECKED=1 ICUDA_LLVM_PREFIX=${ICUDA_LLVM_PREFIX:-} \
    "$ICB_DIR/tinycc" --dry-run "$G/src/ggml-cuda/ggml-cuda.cu" -o "$OBJ/ggml-cuda.o" \
    "-I$G/include" "-I$G/src" "-I$G/src/ggml-cuda" "${defs[@]:0:4}"
  echo "+ then, only if every TU compiled: $ICB_LLVM/bin/llvm-ar rcs $OUT/libggml-cuda.a $OBJ/*.o"
  exit 0
fi

if [ -z "$only" ]; then icb_rm_rf "$OBJ"; icb_rm_rf "$LOGD"; icb_rm_rf "$FAT"; fi
mkdir -p "$OBJ" "$LOGD" "$FAT"
# --only adds to objects from an earlier run: refuse unless that run had the same pins, toolchain and macros, so an
# archive never mixes objects built two different ways
newinfo=$(icb_build_info | grep -v '^icuda '); newdefs=$(printf '%s\n' "${defs[@]}")
if [ -n "$only" ] && [ -n "$(find "$OBJ" -maxdepth 1 -name '*.o' -print -quit)" ]; then
  [ -f "$OUT/build-info.txt" ] && [ -f "$OUT/defs.txt" ] || icb_die "--only: $OBJ holds objects with no build record; rebuild without --only"
  [ "$(grep -v '^icuda ' "$OUT/build-info.txt")" = "$newinfo" ] && [ "$(cat "$OUT/defs.txt")" = "$newdefs" ] || \
    icb_die "--only: the objects in $OBJ were built with other pins, toolchain or macros ($OUT/build-info.txt, defs.txt); rebuild without --only"
fi
printf '%s\n' "$newdefs" > "$OUT/defs.txt"

# the TU list, NUL-separated
all=$OUT/tus.all; list=$OUT/tus.list
find "$G/src/ggml-cuda" "$G/src/ggml-cuda/template-instances" -maxdepth 1 -type f -name '*.cu' -print0 | sort -z > "$all"
total=$(tr -cd '\0' < "$all" | wc -c | tr -d ' ')
[ "$total" -gt 0 ] || icb_die "no .cu files under $G/src/ggml-cuda"
if [ -n "$only" ]; then
  : > "$list"
  read -r -a onlys <<< "$only"
  for b in ${onlys[@]+"${onlys[@]}"}; do
    case "$b" in *[!A-Za-z0-9_.-]*|'') icb_die "--only: bad TU name '$b'";; esac
    n=0
    while IFS= read -r -d '' f; do
      if [ "$(basename "$f" .cu)" = "$b" ]; then printf '%s\0' "$f" >> "$list"; n=$((n + 1)); fi
    done < "$all"
    [ "$n" -eq 1 ] || icb_die "--only: '$b' matches $n TUs"
  done
else
  cp "$all" "$list"
fi
want=$(tr -cd '\0' < "$list" | wc -c | tr -d ' ')

{ icb_build_info | grep '^icuda '; printf '%s\n' "$newinfo"; } > "$OUT/build-info.txt"
export ICUDA_GGML_DIR=$G ICUDA_TINYCC_ARCH=$ICB_TINYCC_ARCH ICUDA_FATBIN_DIR=$FAT ICUDA_CUDA_HOME=$CUDA_HOME
export ICUDA_OBJ_DIR=$OBJ ICUDA_LOG_DIR=$LOGD ICUDA_DEFS_FILE=$OUT/defs.txt ICUDA_IMAGE_CHECKED=1 ICUDA_LLVM_PREFIX=$ICB_LLVM
ICUDA_SYSROOT=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}; export ICUDA_SYSROOT ICUDA_COMPAT_H
icb_log "compiling $want of $total TUs for $ICB_TINYCC_ARCH with $jobs jobs ($ICB_IMAGE)"
start=$(date +%s)
xargs -0 -n1 -P"$jobs" bash "$ICB_DIR/cc-one.sh" < "$list" > "$LOGD/results.txt" || true
ok=$(grep -c '^ok ' "$LOGD/results.txt" || true); fail=$(grep -c '^FAIL ' "$LOGD/results.txt" || true)
icb_log "compiled $ok/$want in $(( $(date +%s) - start )) s; failed: $(grep '^FAIL ' "$LOGD/results.txt" | cut -d' ' -f2 | tr '\n' ' ')"
[ "$fail" -eq 0 ] && [ "$ok" -eq "$want" ] || icb_die "not archiving: $fail failed, $ok of $want ok (logs in $LOGD)"

# M17: archive only a complete object set: one object and one fatbin per TU of the tree
nobj=$(find "$OBJ" -maxdepth 1 -type f -name '*.o' | wc -l | tr -d ' ')
nfat=$(find "$FAT" -maxdepth 1 -type f -name '*.fatbin' | wc -l | tr -d ' ')
[ "$nobj" -eq "$total" ] && [ "$nfat" -eq "$total" ] || icb_die "not archiving: $nobj objects and $nfat fatbins for $total TUs"
tmp=$(mktemp "$OUT/.libggml-cuda.a.XXXXXX")
rm -f -- "$tmp"
find "$OBJ" -maxdepth 1 -type f -name '*.o' -print0 | sort -z | xargs -0 "$ICB_LLVM/bin/llvm-ar" rcs "$tmp"
mv -f "$tmp" "$OUT/libggml-cuda.a"
( cd "$FAT" && find . -maxdepth 1 -type f -name '*.fatbin' | sed 's|^\./||' | sort | while IFS= read -r f; do
    printf '%s  %s\n' "$(icb_sha256 "$f")" "$f"; done ) > "$OUT/fatbins.sha256"
icb_log "archived $OUT/libggml-cuda.a ($(stat -f%z "$OUT/libggml-cuda.a") bytes, $nobj objects); fatbin hashes in $OUT/fatbins.sha256"
