#!/bin/bash
# toolchain/llama.sh - configure and build llama.cpp's CPU-only static tree (<llama>/build-null) at the pinned commit; its
# link lines are what link-llama.sh replays with the CUDA backend inserted.
# Origin: macuda setup.sh @ 4dfe821, function llama() (lines 74-88). Audit E/F row "setup.sh": fix (L19, M16).
# Changes:
#   L19  the checkout must be at pins.env's ICUDA_LLAMA_COMMIT with no local edits (ICUDA_ALLOW_DIRTY=1 builds it,
#        marked -dirty in build-info); macuda checked the commit but not the tree
#   no clone or fetch: this script never reaches the network. With no checkout it prints the commands that make one.
#   M16  LLAMA_OPENSSL defaults OFF (macuda: ON, which linked Homebrew's OpenSSL dylibs by absolute path), and
#        -ffile-prefix-map keeps the build path out of the objects
#   a failed configure or build exits non-zero (as in macuda), and the log tail is shown
# Usage: llama.sh --llama <llama.cpp checkout> [--build <dir>] [--jobs N] [--dry-run]
#   --build  the CMake build directory (default <llama>/build-null); an absolute path elsewhere leaves the checkout
#            untouched, so a checkout another project owns can be built from read-only
#   GGML_NATIVE (default ON), GGML_CPU_ARM_ARCH, LLAMA_OPENSSL (default OFF) as in macuda setup.sh
set -euo pipefail
. "$(dirname "$0")/lib.sh"
d="" jobs="" bdir=""
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
    --dry-run) ICB_DRY=1;;
    --llama) d=${2:?}; shift;;
    --jobs) jobs=${2:?}; shift;;
    --build) bdir=${2:?}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
icb_load_pins
[ -n "$d" ] || icb_die "--llama is required"
if [ ! -d "$d" ]; then
  icb_die "no checkout at $d. Make one (network):
  git clone https://github.com/ggml-org/llama.cpp.git $(printf '%q' "$d") && git -C $(printf '%q' "$d") checkout --detach $ICUDA_LLAMA_COMMIT"
fi
d=$(cd "$d" && pwd -P)
icb_check_llama "$d"
if [ -z "$jobs" ]; then if [ "$ICB_DRY" = 1 ]; then jobs=8; else jobs=$(sysctl -n hw.ncpu); fi; fi
case "$jobs" in *[!0-9]*|0) icb_die "--jobs must be a positive integer";; esac
B=${bdir:-$d/build-null}
case "$B" in /*) ;; *) icb_die "--build must be an absolute path";; esac
pm="-ffile-prefix-map=$d=llama.cpp"
cfg=(cmake -S "$d" -B "$B" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
  -DGGML_METAL=OFF -DGGML_BLAS=OFF -DGGML_ACCELERATE=ON "-DGGML_NATIVE=${GGML_NATIVE:-ON}"
  -DLLAMA_CURL=OFF -DLLAMA_BUILD_TESTS=ON -DLLAMA_BUILD_SERVER=ON "-DLLAMA_OPENSSL=${LLAMA_OPENSSL:-OFF}"
  "-DCMAKE_C_FLAGS=$pm" "-DCMAKE_CXX_FLAGS=$pm")
[ -z "${GGML_CPU_ARM_ARCH:-}" ] || cfg+=("-DGGML_CPU_ARM_ARCH=$GGML_CPU_ARM_ARCH")
bld=(cmake --build "$B" "-j$jobs" --target test-backend-ops llama-bench llama-simple llama-server)
if [ "$ICB_DRY" = 1 ]; then icb_run "${cfg[@]}"; icb_run "${bld[@]}"; exit 0; fi
mkdir -p "$B"
"${cfg[@]}" > "$B/cmake.log" 2>&1 || { tail -20 "$B/cmake.log" >&2; icb_die "cmake configure failed ($B/cmake.log)"; }
"${bld[@]}" > "$B/build.log" 2>&1 || { tail -30 "$B/build.log" >&2; icb_die "cmake build failed ($B/build.log)"; }
icb_log "llama.cpp $(git -C "$d" rev-parse --short HEAD)${ICB_LLAMA_DIRTY:-} built in $B"
