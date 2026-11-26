#!/bin/bash
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
T=$(mktemp -d "/private/tmp/build-llmc-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; fi; }
g() { git -c user.name=t -c user.email=t@t -c commit.gpgsign=false "$@"; }
mkdir -p "$T/repo" "$T/stand" "$T/llvm/bin" "$T/lib"
cp -R "$R/toolchain" "$T/repo/toolchain"
rm -rf "$T/repo/toolchain/test"
. "$T/repo/toolchain/pins.env"
log=$T/calls.log
: > "$log"
for t in docker container brew ioreg cc c++ clang clang++ nvcc xcrun; do
  printf '#!/bin/bash\necho "%s $*" >> "%s"\n' "$t" "$log" > "$T/stand/$t"
  chmod +x "$T/stand/$t"
done
printf '#!/bin/bash\necho "docker $*" >> "%s"\n[ "$1 $2" = "image inspect" ] && echo "%s"\nexit 0\n' "$log" "$ICUDA_CUDA_IMAGE_ID" > "$T/stand/docker"
printf '#!/bin/bash\necho "llvm-clang++ $*" >> "%s"\necho "clang version %s.1.5"\n' "$log" "$ICUDA_LLVM_MAJOR" > "$T/llvm/bin/clang++"
chmod +x "$T/llvm/bin/clang++"
B=$T/repo/toolchain/build-llmc.sh
E=(env -i HOME="$HOME" PATH="$T/stand:/usr/bin:/bin" CONTAINER_RUNTIME=docker ICUDA_OUT="$T/out")

"${E[@]}" bash "$B" --help >"$T/help" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "usage: toolchain/build-llmc.sh --arch" "$T/help"' "--help prints the usage"
"${E[@]}" ICUDA_LIB_DIR="$T/lib" bash "$B" --dry-run >"$T/noarch" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "no ARCH" "$T/noarch"' "no --arch is refused"
"${E[@]}" ICUDA_LIB_DIR="$T/lib" bash "$B" --arch sm_120/.. --dry-run >"$T/badarch" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "is not one this pipeline builds" "$T/badarch"' "an ARCH outside the list is refused"
"${E[@]}" bash "$B" --arch sm_86 --dry-run >"$T/nolib" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "ICUDA_LIB_DIR" "$T/nolib"' "a missing ICUDA_LIB_DIR is refused"
"${E[@]}" ICUDA_LIB_DIR="$T/lib" bash "$B" --arch sm_86 --bogus >"$T/arg" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "unknown argument: --bogus" "$T/arg"' "an unknown argument is refused"
check '[ ! -s "$log" ]' "the refusals ran no tool ($(tr '\n' ';' < "$log"))"

: > "$log"
"${E[@]}" ICUDA_LIB_DIR="$T/lib" bash "$B" --arch sm_86 --llmc "$T/llmc" --dry-run >"$T/dry" 2>&1; rc=$?
check '[ "$rc" = 0 ]' "the dry run succeeds (rc $rc)"
check '[ ! -s "$log" ]' "the dry run calls no docker, brew, ioreg or compiler ($(tr '\n' ';' < "$log"))"
check '[ "$(grep -c -- "--pull=never --network=none" "$T/dry")" = 2 ]' "both device compiles run in the pinned image with no pull and no network"
check 'grep -q "nvidia/cuda@$ICUDA_CUDA_IMAGE_DIGEST" "$T/dry" && ! grep -q "nvidia/cuda:" "$T/dry"' "the image is named by digest, never by tag"
check 'grep -q -- "-v $T/llmc:/ggml:ro" "$T/dry"' "the llm.c tree is mounted read-only"
check '[ "$(grep -c -- "-include $T/repo/toolchain/llmc-host-compat.h" "$T/dry")" = 2 ]' "both host compiles force-include llmc-host-compat.h"
for t in test_gpt2fp32cu train_gpt2fp32cu; do
  check 'grep -E -- "libicudart\.a .*libicublas\.a .*libicuda\.a .*libLLVMDemangle\.a .* -o $T/out/sm_86/bin/$t\$" "$T/dry" | grep -q "$T/lib/libicudart.a"' "$t links the shim, libicuda and LLVMDemangle from ICUDA_LIB_DIR"
done
check '[ ! -e "$T/out/sm_86" ]' "the dry run writes no output tree"

LE=("${E[@]}" ICUDA_LIB_DIR="$T/lib" ICUDA_LLVM_PREFIX="$T/llvm")
: > "$log"
"${LE[@]}" bash "$B" --arch sm_86 --llmc "$T/none" >"$T/nollmc" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "no llm.c checkout at $T/none" "$T/nollmc"' "a missing llm.c checkout is refused"
mkdir -p "$T/llmc"
g -C "$T/llmc" init -q
printf 'x\n' > "$T/llmc/train_gpt2_fp32.cu"; g -C "$T/llmc" add -A; g -C "$T/llmc" commit -qm x
"${LE[@]}" bash "$B" --arch sm_86 --llmc "$T/llmc" >"$T/wrong" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "not the pinned $ICUDA_LLMC_COMMIT" "$T/wrong"' "a checkout at another commit is refused"
sed -i '' "s/^ICUDA_LLMC_COMMIT=.*/ICUDA_LLMC_COMMIT=$(git -C "$T/llmc" rev-parse HEAD)/" "$T/repo/toolchain/pins.env"
printf 'edit\n' >> "$T/llmc/train_gpt2_fp32.cu"
"${LE[@]}" bash "$B" --arch sm_86 --llmc "$T/llmc" >"$T/edited" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "has local edits; llm.c is built unmodified" "$T/edited"' "a pinned checkout with local edits is refused"
git -C "$T/llmc" checkout -q -- .
"${LE[@]}" ICUDA_CUDA_HOME="$T/nocuda" bash "$B" --arch sm_86 --llmc "$T/llmc" >"$T/nohdr" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "no CUDA headers in $T/nocuda" "$T/nohdr"' "missing CUDA headers are refused"
mkdir -p "$T/cuda/include"; : > "$T/cuda/include/cublas_v2.h"
"${LE[@]}" ICUDA_CUDA_HOME="$T/cuda" bash "$B" --arch sm_86 --llmc "$T/llmc" >"$T/nolibs" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "missing link input $T/lib/libicudart.a" "$T/nolibs"' "a missing link input is refused"
check '! grep -qE "^docker (run|pull)|^(brew|ioreg|cc|c\+\+|clang|clang\+\+|nvcc) " "$log"' "the refused real runs only inspected the image ($(tr '\n' ';' < "$log"))"
check '[ ! -e "$T/out/sm_86/bin" ]' "the refused real runs wrote no binaries"
printf 'build-llmc-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
