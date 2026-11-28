#!/bin/bash
# New file (no macuda origin).
set -uo pipefail
. "$(dirname "$0")/lib.sh"

usage() { echo 'usage: toolchain/build-cuda-samples.sh [--samples DIR] [--no-run] [NAME...]  (env: ICUDA_LIB_DIR (default build/sm86), ICUDA_CUDA_HOME (default $ICUDA_OUT/cuda-13), ICUDA_OUT, ICUDA_LLVM_PREFIX, ICUDA_SYSROOT, DOCKER_CONTEXT)'; }
cs=$ICB_ROOT/third_party/cuda-samples run=1 only=()
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --samples) cs=${2:?--samples needs a directory}; shift;;
    --no-run) run=0;;
    -*) icb_die "unknown argument: $1 (see --help)";;
    *) only+=("$1");;
  esac
  shift
done
set -e
icb_not_root
icb_arch sm_86
case "$cs" in /*) ;; *) cs=$(cd "$cs" 2>/dev/null && pwd -P) || icb_die "no directory $cs";; esac
LIBDIR=${ICUDA_LIB_DIR:-$ICB_ROOT/build/sm86}
icb_image; icb_runtime; icb_check_image
icb_llvm
icb_out
CUDA_HOME=${ICUDA_CUDA_HOME:-$ICB_OUT/cuda-13}
TRIAGE=$ICB_DIR/cuda-samples.triage
OUT=$ICB_OUT/$ICB_ARCH/cuda-samples
libs=("$LIBDIR/libicudart.a" "$LIBDIR/libicublas.a" "$LIBDIR/libicuda.a" "$ICB_LLVM/lib/libLLVMDemangle.a")

[ -d "$cs/.git" ] || icb_die "no cuda-samples checkout at $cs (toolchain/fetch-cuda-samples.sh)"
head=$(git -C "$cs" rev-parse HEAD)
[ "$head" = "$ICUDA_CUDA_SAMPLES_COMMIT" ] || icb_die "$cs is at $head, not the pinned $ICUDA_CUDA_SAMPLES_COMMIT"
[ -z "$(git -C "$cs" status --porcelain)" ] || icb_die "$cs has local changes; the samples are built unmodified"
[ -f "$CUDA_HOME/include/cuda_runtime.h" ] || icb_die "no CUDA headers in $CUDA_HOME (set ICUDA_CUDA_HOME)"
for f in "${libs[@]}"; do [ -f "$f" ] || icb_die "missing link input $f (set ICUDA_LIB_DIR)"; done
[ -f "$TRIAGE" ] || icb_die "missing $TRIAGE"

listed=$(grep -v '^#' "$TRIAGE" | cut -f1 | sort)
found=$(cd "$cs/Samples" && grep -l add_executable $(find . -name CMakeLists.txt) | xargs -n1 dirname | sed 's|^\./||' | sort)
[ "$listed" = "$found" ] || icb_die "$TRIAGE does not list exactly the samples of the checkout:
$(diff <(printf '%s\n' "$listed") <(printf '%s\n' "$found") | grep '^[<>]')"

sysroot=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}
icb_rm_rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/logs" "$OUT/work" "$OUT/run"
export ICUDA_GGML_DIR=$cs ICUDA_TINYCC_ARCH=$ICB_TINYCC_ARCH ICUDA_CUDA_HOME=$CUDA_HOME
export ICUDA_COMPAT_H=$ICB_DIR/cuda-samples-host-compat.h ICUDA_IMAGE_CHECKED=1 ICUDA_SYSROOT=$sysroot ICUDA_LLVM_PREFIX=$ICB_LLVM
nm=$ICB_LLVM/bin/llvm-nm
have=$("$nm" --defined-only "${libs[@]}" 2>/dev/null | awk '$2 ~ /^[TDS]$/ {print $3}' | sort -u)
RES=$OUT/results.tsv
printf 'sample\tbucket\tbuild\tdetail\tmissing\tnull_run\tlaunches\tbuild_id\n' > "$RES"

oneline() { tr '\t\n' '  ' | sed 's/  */ /g; s/^ //; s/ $//' | cut -c1-400; }
firsterr() { grep -m3 -E 'error|Error|fatal' "$1" | sed "s|$cs/||g; s|$ICB_ROOT/||g" | oneline; }

build_one() {
  local rel=$1 srcs=$2 name dir w log objs=() s o kind fail="" missing bad id tmp
  name=$(basename "$rel") dir=$cs/Samples/$rel w=$OUT/work/$name log=$OUT/logs/$name
  mkdir -p "$w/obj" "$w/fat" "$log"
  local inc=("-I$cs/Common" "-I$dir")
  [ -d "$dir/inc" ] && inc+=("-I$dir/inc")
  for s in $srcs; do
    o=$w/obj/${s//\//_}.o
    case "$s" in
      *.cu)
        if ! ICUDA_FATBIN_DIR=$w/fat nice -n 19 "$ICB_DIR/tinycc" "$dir/$s" -o "$o" "${inc[@]}" > "$log/$(basename "$s").log" 2>&1; then
          if [ -f "$w/fat/$(basename "$s" .cu).fatbin" ]; then kind=host; else kind=device; fi
          fail="$fail${fail:+; }$s ($kind): $(firsterr "$log/$(basename "$s").log")"
        fi;;
      *.cpp|*.c)
        local cc=("$ICB_LLVM/bin/clang++" -std=c++17) ; [ "${s##*.}" = c ] && cc=("$ICB_LLVM/bin/clang" -std=c11)
        if ! nice -n 19 "${cc[@]}" -O2 -DNDEBUG -isysroot "$sysroot" "${inc[@]}" "-I$CUDA_HOME/include" -c "$dir/$s" -o "$o" > "$log/$(basename "$s").log" 2>&1; then
          fail="$fail${fail:+; }$s (host): $(firsterr "$log/$(basename "$s").log")"
        fi;;
      *) fail="$fail${fail:+; }$s: unknown source type";;
    esac
    objs+=("$o")
  done
  if [ -n "$fail" ]; then printf '%s\tA\tcompile error\t%s\t-\tnot run\t-\t-\n' "$rel" "$fail" >> "$RES"; return; fi
  missing=$(comm -13 <(printf '%s\n' "$have") <("$nm" -u "${objs[@]}" 2>/dev/null | awk '{print $NF}' | grep -E '^_(cuda|cublas|__cuda|cu[A-Z])' | sort -u) | sed 's/^_//' | tr '\n' ' ' | sed 's/ $//')
  tmp=$OUT/bin/.$name.tmp
  if ! nice -n 19 "$ICB_LLVM/bin/clang++" -isysroot "$sysroot" "${objs[@]}" "${libs[@]}" -lc++ -lpthread -o "$tmp" > "$log/link.log" 2>&1; then
    rm -f -- "$tmp"
    printf '%s\tA\tlink error\t%s\t%s\tnot run\t-\t-\n' "$rel" "$(grep -m4 -E 'Undefined|error|"_' "$log/link.log" | oneline)" "${missing:--}" >> "$RES"
    return
  fi
  bad=$(otool -L "$tmp" | tail -n +2 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/)' || true)
  if [ -n "$bad" ]; then
    rm -f -- "$tmp"
    printf '%s\tA\tlink error\tnon-system dylibs: %s\t%s\tnot run\t-\t-\n' "$rel" "$(printf '%s' "$bad" | oneline)" "${missing:--}" >> "$RES"
    return
  fi
  mv -f "$tmp" "$OUT/bin/$name"
  id=$(strings -a "$OUT/bin/$name" | grep '^icuda ' | sort -u | tr '\n' ' ' | sed 's/ $//')
  local nr="not run" nl=-
  if [ "$run" = 1 ]; then
    local r=$OUT/run/$name rc
    cp -R "$dir/." "$r"
    (cd "$r" && env -i PATH=/usr/bin:/bin ICUDA_NULL_DEVICE=1 perl -e 'alarm shift; exec @ARGV or exit 127' 60 "$OUT/bin/$name" < /dev/null > "$log/null-run.log" 2>&1)
    rc=$?
    nl=$(grep -c 'tinynv: would launch' "$log/null-run.log" || true)
    case "$rc" in
      142) nr="timeout 60 s";;
      13[0-9]|1[4-9][0-9]) nr="signal $((rc - 128))";;
      *) nr="exit $rc";;
    esac
    local note
    note=$(grep -E '^\[icudart\]|^tinynv:|^libicuda' "$log/null-run.log" | grep -vE 'running on the null device|libicuda build|no gpu opened|would launch|stats:' | head -2 | oneline)
    [ -z "$note" ] || nr="$nr; $note"
  fi
  printf '%s\tA\tbuilt\t-\t%s\t%s\t%s\t%s\n' "$rel" "${missing:--}" "$nr" "$nl" "${id:-none}" >> "$RES"
}

set +e
while IFS=$'\t' read -r rel bucket needs srcs note; do
  case "$rel" in ''|'#'*) continue;; esac
  if [ ${#only[@]} -gt 0 ]; then
    hit=0; for n in "${only[@]}"; do [ "$n" = "$(basename "$rel")" ] && hit=1; done
    [ "$hit" = 1 ] || continue
  fi
  if [ "$bucket" != A ]; then
    printf '%s\tB\tout of scope\t%s\t-\tnot run\t-\t-\n' "$rel" "$note" >> "$RES"
    continue
  fi
  icb_log "building $rel"
  build_one "$rel" "$srcs"
  tail -n 1 "$RES" | awk -F'\t' '{printf "  %s: %s%s%s\n", $1, $3, ($6 != "not run" ? ", null device: " $6 : ""), ($4 != "-" ? " | " substr($4, 1, 160) : "")}' >&2
done < "$TRIAGE"
set -e

[ -z "$(git -C "$cs" status --porcelain)" ] || icb_die "the build or a run changed the cuda-samples checkout"
{ icb_build_info | sed '/^llama.cpp /d'; printf 'cuda-samples %s %s\n' "$ICUDA_CUDA_SAMPLES_TAG" "$ICUDA_CUDA_SAMPLES_COMMIT"; printf 'libs %s\n' "$LIBDIR"; } > "$OUT/build-info.txt"

echo "per-sample results: $RES (logs in $OUT/logs)"
awk -F'\t' 'NR > 1 {printf "%-55s %-13s %s\n", $1, $3, ($3 == "built" ? $6 : "")}' "$RES"
echo
awk -F'\t' 'NR > 1 {t++; b[$2]++; r[$3]++; if ($3 == "built") { split($6, x, ";"); n[x[1]]++ } }
  END {
    printf "samples: %d  bucket A: %d  bucket B: %d\n", t, b["A"], b["B"]
    printf "built: %d  compile error: %d  link error: %d  out of scope: %d\n", r["built"], r["compile error"], r["link error"], r["out of scope"]
    for (k in n) printf "null device: %s: %d\n", k, n[k]
  }' "$RES"
