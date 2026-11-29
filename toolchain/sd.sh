#!/bin/bash
# Origin: macuda setup.sh @ 4dfe821, functions sd() (lines 89-111) and link() (lines 156-158).
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { echo 'usage: toolchain/sd.sh --arch sm_86|sm_89|sm_120a|multi [--sd DIR] [--build DIR] [--jobs N] [--out FILE] [--dry-run] [build] [link]  (link env: ICUDA_LIB_DIR required; ICUDA_OUT)'; }
d=$ICB_ROOT/third_party/stable-diffusion.cpp bdir="" jobs="" arch=${ICUDA_ARCH:-} out="" steps=() dry=()
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1; dry=(--dry-run);;
    --sd) d=${2:?--sd needs a directory}; shift;;
    --build) bdir=${2:?--build needs a directory}; shift;;
    --jobs) jobs=${2:?--jobs needs a number}; shift;;
    --arch) arch=${2:?--arch needs a value}; shift;;
    --out) out=${2:?--out needs a file}; shift;;
    build|link) steps+=("$1");;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
icb_load_pins
[ "${#steps[@]}" -gt 0 ] || steps=(build link)
case " ${steps[*]} " in *" link "*) icb_arch "$arch";; esac
P=$ICB_DIR/patches/stable-diffusion.cpp-upstream-ggml.patch
if [ ! -d "$d" ]; then
  icb_die "no checkout at $d. Make one: toolchain/fetch-sd.sh (network) or toolchain/fetch-sd.sh --from LOCAL_GIT_REPO"
fi
d=$(cd "$d" && pwd -P)
B=${bdir:-$d/build-null}
case "$B" in /*) ;; *) icb_die "--build must be an absolute path";; esac
if [ -z "$jobs" ]; then if [ "$ICB_DRY" = 1 ]; then jobs=8; else jobs=$(sysctl -n hw.ncpu); fi; fi
case "$jobs" in *[!0-9]*|0) icb_die "--jobs must be a positive integer";; esac

diff_head() { git -C "$d" diff --binary --no-color --no-ext-diff HEAD "$@" -- . ':!ggml'; }

untracked() {
  local rel=""
  case "$B/" in "$d"/*) rel=${B#"$d"/}/;; esac
  git -C "$d" ls-files --others -- . ':!ggml' | while IFS= read -r f; do
    case "$f" in "$rel"*) [ -n "$rel" ] && continue;; esac
    printf '%s\n' "$f"
  done
}

patched_tree() {
  local idx tree
  idx=$(mktemp "${TMPDIR:-/tmp}/sd-index.XXXXXX")
  GIT_INDEX_FILE=$idx git -C "$d" read-tree HEAD && GIT_INDEX_FILE=$idx git -C "$d" apply --cached "$P" \
    && tree=$(GIT_INDEX_FILE=$idx git -C "$d" write-tree) || { rm -f -- "$idx"; icb_die "$(basename "$P") does not apply to the pinned commit"; }
  rm -f -- "$idx"
  printf '%s\n' "$tree"
}

prepare() {
  local head llama target extra tree
  head=$(git -C "$d" rev-parse HEAD 2>/dev/null) || icb_die "$d is not a git checkout"
  [ "$head" = "$ICUDA_SD_COMMIT" ] || icb_die "$d is at $head, not the pinned $ICUDA_SD_COMMIT"
  [ -L "$d/ggml" ] && [ -d "$d/ggml/" ] || icb_die "$d/ggml must be a symlink to a pinned llama.cpp checkout's ggml:
  rmdir $(printf '%q' "$d/ggml") && ln -s ../llama.cpp/ggml $(printf '%q' "$d/ggml")"
  target=$(cd "$d/ggml/" && pwd -P)
  llama=$(dirname "$target")
  [ "$(basename "$target")" = ggml ] && [ "$(git -C "$llama" rev-parse --show-toplevel 2>/dev/null)" = "$llama" ] || \
    icb_die "$d/ggml resolves to $target, not the ggml directory at the top of a llama.cpp checkout"
  ICB_DRY=0 icb_check_llama "$llama"
  [ -z "${ICB_LLAMA_DIRTY:-}" ] || icb_die "$llama has local edits; sd.cpp is built against the pinned ggml unmodified"
  extra=$(git -C "$llama" ls-files --others -- ggml)
  [ -z "$extra" ] || icb_die "$llama/ggml holds untracked files; sd.cpp is built against the pinned ggml unmodified:
$(printf '%s\n' "$extra" | sed 's/^/  /')"
  SD_LLAMA=$llama
  extra=$(untracked)
  [ -z "$extra" ] || icb_die "$d holds untracked files (CMake would see them):
$(printf '%s\n' "$extra" | sed 's/^/  /')"
  tree=$(patched_tree)
  if [ -z "$(diff_head)" ]; then
    icb_run git -C "$d" apply "$P"
    icb_log "applied $(basename "$P")"
  elif [ "$(diff_head)" = "$(git -C "$d" diff --binary --no-color --no-ext-diff HEAD "$tree" -- . ':!ggml')" ]; then
    icb_log "$(basename "$P") already applied, and nothing else"
  else
    icb_die "$d is neither the pinned commit nor the pinned commit plus exactly $(basename "$P"):
$(git -C "$d" diff --stat "$tree" -- . ':!ggml' | sed 's/^/  /')"
  fi
}

build() {
  local pm cfg bld
  pm="-ffile-prefix-map=$d=stable-diffusion.cpp -ffile-prefix-map=$SD_LLAMA=llama.cpp"
  cfg=(cmake -S "$d" -B "$B" -DCMAKE_BUILD_TYPE=Release -DSD_BUILD_SHARED_LIBS=OFF
    -DGGML_METAL=OFF "-DGGML_NATIVE=${GGML_NATIVE:-ON}" -DSD_WEBP=OFF -DSD_WEBM=OFF -DSD_SERVER_BUILD_FRONTEND=OFF
    "-DCMAKE_C_FLAGS=$pm" "-DCMAKE_CXX_FLAGS=$pm")
  [ -z "${GGML_CPU_ARM_ARCH:-}" ] || cfg+=("-DGGML_CPU_ARM_ARCH=$GGML_CPU_ARM_ARCH")
  bld=(cmake --build "$B" "-j$jobs" --target sd-cli)
  if [ "$ICB_DRY" = 1 ]; then icb_run "${cfg[@]}"; icb_run "${bld[@]}"; return 0; fi
  mkdir -p "$B"
  "${cfg[@]}" > "$B/cmake.log" 2>&1 || { tail -20 "$B/cmake.log" >&2; icb_die "cmake configure failed ($B/cmake.log)"; }
  "${bld[@]}" > "$B/build.log" 2>&1 || { tail -30 "$B/build.log" >&2; icb_die "cmake build failed ($B/build.log)"; }
  icb_log "stable-diffusion.cpp $(git -C "$d" rev-parse --short HEAD) built in $B"
}

link() {
  if [ -z "$out" ]; then icb_out; out=$ICB_OUT/$ICB_ARCH/bin/sd-cli; fi
  "$ICB_DIR/link-llama.sh" ${dry[@]+"${dry[@]}"} --arch "$ICB_ARCH" --llama-build "$B" \
    --target-dir examples/cli --target sd-cli --out "$out" || icb_die "link of sd-cli failed"
}

prepare
for s in "${steps[@]}"; do "$s"; done
