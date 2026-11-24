# shellcheck shell=bash
# shellcheck disable=SC2034  # the ICB_* results are read by the scripts that source this file
# toolchain/lib.sh - shared helpers for iCuda's CUDA build pipeline. Sourced, never run. bash 3.2 compatible (macOS /bin/bash).
# New file (no macuda origin). It is where the audit E/F fixes for module F live, so every script gets them alike:
#   H6   the CUDA image by digest from toolchain/pins.env, --pull=never, refused when unpinned unless ICUDA_ALLOW_UNPINNED=1
#   L17  containers run as the calling user (--user), with --network=none; nothing in the pipeline runs as root
#   M13  temporary files from mktemp, under the pipeline's own output directory, never fixed names in /tmp
#   M16  paths found from this file's own location; ICUDA_LLVM_PREFIX instead of a hardcoded /opt/homebrew
#   M14  the LLVM major version checked against the pin
#   L18/L20  ARCH matched against an exact list; rm -rf only on a checked path inside the output directory
#
# Environment it reads (all optional):
#   ICUDA_OUT                    output root (default: build/cuda, inside the Makefile's git-ignored output directory)
#   ICUDA_ALLOW_UNPINNED=1       allow an unpinned CUDA image (pins.env digest missing, or ICUDA_CUDA_IMAGE set)
#   ICUDA_CUDA_IMAGE             image reference override; honoured only with ICUDA_ALLOW_UNPINNED=1
#   ICUDA_ALLOW_UNTESTED_RUNTIME=1  allow Apple's `container` runtime (its flags were never run against this pipeline)
#   ICUDA_LLVM_PREFIX            Homebrew LLVM prefix (default: `brew --prefix llvm`)
#   ICUDA_ALLOW_LLVM_MISMATCH=1  allow an LLVM major version other than the pinned one

# The C locale for every check below and every tool the pipeline runs: bracket ranges such as [A-Z] and [a-f] in a
# case pattern are then byte ranges, not collation ranges that can admit other letters.
LC_ALL=C; export LC_ALL

ICB_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ICB_ROOT=$(dirname "$ICB_DIR")
ICB_DRY=${ICB_DRY:-0}
ICB_PROG=$(basename "$0")

icb_die() { printf '%s: %s\n' "$ICB_PROG" "$*" >&2; exit 1; }
icb_log() { printf '%s: %s\n' "$ICB_PROG" "$*" >&2; }

# a command line, quoted so that it can be pasted back into a shell
icb_quote() { local a out=""; for a in "$@"; do out="$out $(printf '%q' "$a")"; done; printf '%s\n' "${out# }"; }

# run, or under --dry-run print, a command
icb_run() {
  if [ "$ICB_DRY" = 1 ]; then printf '+ %s\n' "$(icb_quote "$@")"; return 0; fi
  "$@"
}

icb_not_root() { [ "$(id -u)" -ne 0 ] || icb_die "refusing to run as root: nothing in this pipeline needs it"; }

# Resolve a destination without creating it. Resolve existing symlinks physically,
# and refuse dangling symlinks rather than treating them as missing directories.
icb_resolve_dir() {
  local path=$1 suffix= leaf
  case "$path" in /*) ;; *) path=$PWD/$path ;; esac
  case "$path/" in */../*) return 1 ;; esac
  while [ "$path" != / ]; do
    path=${path%/}
    leaf=${path##*/}
    if [ "$leaf" = . ]; then
      path=${path%/*}; path=${path:-/}
      continue
    fi
    [ ! -d "$path" ] || break
    [ ! -e "$path" ] && [ ! -L "$path" ] || return 1
    suffix=/$leaf$suffix
    path=${path%/*}; path=${path:-/}
  done
  path=$(cd "$path" && pwd -P) || return 1
  printf '%s\n' "${path%/}$suffix"
}

icb_contained_dest() {
  local root resolved
  root=$(icb_resolve_dir "$ICB_ROOT/$1") || return 1
  [ "$root" = "$ICB_ROOT/$1" ] || return 1
  resolved=$(icb_resolve_dir "$2") || return 1
  case "$resolved" in "$root"|"$root"/*) printf '%s\n' "$resolved" ;; *) return 1 ;; esac
}

# The output root. Created on demand; resolved to a physical path so the containment check in icb_rm_rf holds.
icb_out() {
  local o=${ICUDA_OUT:-$ICB_ROOT/build/cuda}
  case "$o" in /*) ;; *) icb_die "ICUDA_OUT must be an absolute path (got '$o')";; esac
  if [ "$ICB_DRY" = 1 ] && [ ! -d "$o" ]; then ICB_OUT=$o; return 0; fi
  mkdir -p "$o" || icb_die "cannot create $o"
  ICB_OUT=$(cd "$o" && pwd -P)
}

# rm -rf on a path that must be a strict descendant of ICB_OUT (L18, L20: nothing outside the output tree, ever)
icb_rm_rf() {
  local p=$1 parent
  [ -n "${ICB_OUT:-}" ] && [ -n "$p" ] || icb_die "icb_rm_rf: empty path or output root"
  case "$p" in /*) ;; *) icb_die "icb_rm_rf: not absolute: $p";; esac
  case "/$p/" in */../*|*/./*) icb_die "icb_rm_rf: refusing a path with . or .. components: $p";; esac
  [ -e "$p" ] || [ -L "$p" ] || return 0
  parent=$(cd "$(dirname "$p")" && pwd -P) || icb_die "icb_rm_rf: cannot resolve $(dirname "$p")"
  case "$parent/" in "$ICB_OUT"/*) ;; *) icb_die "icb_rm_rf: $p is not inside $ICB_OUT";; esac
  icb_run rm -rf -- "$p"
}

# A path that goes into `-v host:container[:ro]`: the runtime splits that on ':' (and some on ','), so refuse rather
# than mount the wrong directory.
icb_mountable() {
  case "$ICB_DRY:$1" in "1:<"*">") return 0;; esac   # a --dry-run placeholder
  case "$1" in *:*|*,*) icb_die "path not usable as a bind mount (contains ':' or ','): $1";; esac
  case "$1" in /*) ;; *) icb_die "bind mount source must be absolute: $1";; esac
}

# pins.env: KEY=value lines, values without quotes, spaces or expansions; nothing in it is executed. Only the keys in
# ICB_PIN_KEYS are accepted: a pin can only narrow what is built. Every switch that loosens a check
# (ICUDA_ALLOW_*, ICUDA_CUDA_IMAGE, ICUDA_OUT ...) is read from the environment only, never from this file.
ICB_PIN_KEYS="ICUDA_CUDA_IMAGE_REPO ICUDA_CUDA_IMAGE_TAG ICUDA_CUDA_IMAGE_DIGEST ICUDA_CUDA_IMAGE_ID ICUDA_CUDA_IMAGE_PLATFORM ICUDA_CUDA_VERSION ICUDA_LLAMA_COMMIT ICUDA_LLVM_MAJOR ICUDA_MACUDA_COMMIT ICUDA_MODEL_NAME ICUDA_MODEL_URL ICUDA_MODEL_SHA256 ICUDA_MODEL_SIZE"
icb_load_pins() {
  local f=$ICB_DIR/pins.env line key val n=0
  [ -f "$f" ] || icb_die "missing $f"
  # the pins come from the file alone: a key the file lacks must not be supplied by the caller's environment
  local k seen=" "
  for k in $ICB_PIN_KEYS; do unset "$k"; done
  while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in ''|'#'*) continue;; esac
    key=${line%%=*}; val=${line#*=}
    case "$key" in ''|*[!A-Z0-9_]*) icb_die "pins.env: bad key in: $line";; esac
    case " $ICB_PIN_KEYS " in *" $key "*) ;; *) icb_die "pins.env: '$key' is not a pin key (allowed: $ICB_PIN_KEYS)";; esac
    case "$seen" in *" $key "*) icb_die "pins.env: $key is set twice";; esac
    seen="$seen$key "
    case "$val" in *[!A-Za-z0-9_.:/@+-]*) icb_die "pins.env: value of $key has characters outside [A-Za-z0-9_.:/@+-]";; esac
    printf -v "$key" '%s' "$val"; n=$((n + 1))
  done < "$f"
  [ "$n" -gt 0 ] || icb_die "pins.env holds no pins"
  : "${ICUDA_CUDA_IMAGE_REPO:?pins.env: ICUDA_CUDA_IMAGE_REPO missing}" "${ICUDA_CUDA_IMAGE_PLATFORM:?pins.env: ICUDA_CUDA_IMAGE_PLATFORM missing}"
  : "${ICUDA_LLAMA_COMMIT:?pins.env: ICUDA_LLAMA_COMMIT missing}" "${ICUDA_LLVM_MAJOR:?pins.env: ICUDA_LLVM_MAJOR missing}"
}

icb_is_sha256() { case "$1" in sha256:*) ;; *) return 1;; esac; local h=${1#sha256:}; [ ${#h} -eq 64 ] && case "$h" in *[!0-9a-f]*) return 1;; esac; }

# Sets ICB_IMAGE (what the runtime is given) and ICB_PINNED (1 when it is repo@digest from pins.env).
icb_image() {
  icb_load_pins
  ICB_PINNED=0
  if [ -n "${ICUDA_CUDA_IMAGE:-}" ]; then
    [ "${ICUDA_ALLOW_UNPINNED:-0}" = 1 ] || icb_die "ICUDA_CUDA_IMAGE=$ICUDA_CUDA_IMAGE overrides the pinned image; set ICUDA_ALLOW_UNPINNED=1 to allow an unpinned build"
    ICB_IMAGE=$ICUDA_CUDA_IMAGE
  elif icb_is_sha256 "${ICUDA_CUDA_IMAGE_DIGEST:-}"; then
    ICB_IMAGE="$ICUDA_CUDA_IMAGE_REPO@$ICUDA_CUDA_IMAGE_DIGEST"; ICB_PINNED=1
  else
    # TODO(main session, with network) only if pins.env ever loses its digest: see docs/build.md "Pinning the image"
    [ "${ICUDA_ALLOW_UNPINNED:-0}" = 1 ] || icb_die "the CUDA image is not pinned by digest (toolchain/pins.env ICUDA_CUDA_IMAGE_DIGEST); refusing. ICUDA_ALLOW_UNPINNED=1 builds from the tag, unpinned"
    ICB_IMAGE="$ICUDA_CUDA_IMAGE_REPO:${ICUDA_CUDA_IMAGE_TAG:?pins.env: no digest and no tag}"
  fi
  [ "$ICB_PINNED" = 1 ] || icb_log "WARNING: UNPINNED CUDA image $ICB_IMAGE (ICUDA_ALLOW_UNPINNED=1): device code from this build has no provenance"
}

# Sets ICB_RT. Docker is the tested runtime; Apple's `container` is refused unless asked for, because none of the
# flags below has been run with it in this pipeline (in particular --pull=never, which it is not known to accept).
icb_runtime() {
  ICB_RT=$(bash "$ICB_DIR/container-runtime.sh") || icb_die "container-runtime.sh failed"
  case "$(basename "$ICB_RT")" in
    docker) ;;
    container) [ "${ICUDA_ALLOW_UNTESTED_RUNTIME:-0}" = 1 ] || icb_die "Apple 'container' is untested with this pipeline; use Docker (CONTAINER_RUNTIME=docker) or set ICUDA_ALLOW_UNTESTED_RUNTIME=1";;
    *) [ "${ICUDA_ALLOW_UNTESTED_RUNTIME:-0}" = 1 ] || icb_die "runtime '$ICB_RT' is untested with this pipeline; set ICUDA_ALLOW_UNTESTED_RUNTIME=1 to try it";;
  esac
}

# The image must already be on this machine, and be the one pinned. Never pulls: an absent image is an error that
# names the one command to fetch it, by digest.
icb_check_image() {
  local id
  if [ "$ICB_DRY" = 1 ]; then printf '+ (check) %s image inspect %s  [expect Id %s]\n' "${ICB_RT:-docker}" "$ICB_IMAGE" "${ICUDA_CUDA_IMAGE_ID:-?}"; return 0; fi
  command -v "$ICB_RT" >/dev/null 2>&1 || icb_die "no container runtime '$ICB_RT' on PATH"
  id=$("$ICB_RT" image inspect --format '{{.Id}}' "$ICB_IMAGE" 2>/dev/null) || \
    icb_die "image $ICB_IMAGE is not present locally (this pipeline never pulls). Fetch it by digest, with network:  $ICB_RT pull --platform $ICUDA_CUDA_IMAGE_PLATFORM $ICB_IMAGE"
  if [ "$ICB_PINNED" = 1 ]; then
    # Docker's classic store reports the config digest (pins.env ICUDA_CUDA_IMAGE_ID); the containerd store reports
    # the manifest digest it was pulled by. Anything else is not the pinned image.
    [ "$id" = "${ICUDA_CUDA_IMAGE_ID:-}" ] || [ "$id" = "$ICUDA_CUDA_IMAGE_DIGEST" ] || \
      icb_die "image $ICB_IMAGE resolves to Id $id, not the pinned ${ICUDA_CUDA_IMAGE_ID:-?}; refusing"
  fi
}

# icb_container <runtime options...> -- <entrypoint> [args...]
# One container, as the calling user, with no network and no pull. The entrypoint is given explicitly so the image's
# own entrypoint script (a banner on stdout and shell setup) never runs.
icb_container() {
  local opts=() ep
  while [ $# -gt 0 ] && [ "$1" != -- ]; do opts+=("$1"); shift; done
  [ "${1:-}" = -- ] || icb_die "icb_container: missing --"; shift
  ep=${1:?icb_container: no entrypoint}; shift
  local pull=(--pull=never)
  [ "$(basename "${ICB_RT:-docker}")" = docker ] || pull=()
  icb_run "$ICB_RT" run --rm ${pull[@]+"${pull[@]}"} --network=none --platform "$ICUDA_CUDA_IMAGE_PLATFORM" \
    --user "$(id -u):$(id -g)" ${opts[@]+"${opts[@]}"} --entrypoint "$ep" "$ICB_IMAGE" "$@"
}

# ARCH, matched exactly (L18). Sets ICB_TINYCC_ARCH (the nvcc -gencode list for ggml) and ICB_CUBIN_ARCHES (which
# committed-kernel family rides in the shim: sm_89 runs the sm_86 kernels).
icb_arch() {
  case "${1:-}" in
    sm_86)   ICB_TINYCC_ARCH=sm_86;       ICB_CUBIN_ARCHES=sm_86 ;;
    sm_89)   ICB_TINYCC_ARCH=sm_89;       ICB_CUBIN_ARCHES=sm_86 ;;
    sm_120a) ICB_TINYCC_ARCH=sm_120a;     ICB_CUBIN_ARCHES=sm_120 ;;
    multi)   ICB_TINYCC_ARCH=sm_86,sm_120a; ICB_CUBIN_ARCHES="sm_86 sm_120" ;;
    '') icb_die "no ARCH: pass --arch sm_86|sm_89|sm_120a|multi (or ICUDA_ARCH)";;
    *) icb_die "ARCH=$1 is not one this pipeline builds (sm_86, sm_89, sm_120a, multi)";;
  esac
  ICB_ARCH=$1
}

# Homebrew LLVM, located once (M16) and held to the pinned major version (M14). Sets ICB_LLVM.
icb_llvm() {
  local p=${ICUDA_LLVM_PREFIX:-} v major
  if [ -z "$p" ]; then
    if [ "$ICB_DRY" = 1 ]; then ICB_LLVM='<ICUDA_LLVM_PREFIX>'; return 0; fi
    command -v brew >/dev/null 2>&1 || icb_die "set ICUDA_LLVM_PREFIX to an LLVM $ICUDA_LLVM_MAJOR install (no brew to ask)"
    p=$(brew --prefix llvm 2>/dev/null) || icb_die "brew --prefix llvm failed; set ICUDA_LLVM_PREFIX"
  fi
  [ -x "$p/bin/clang++" ] || icb_die "no clang++ in $p/bin"
  ICB_LLVM=$p
  [ "$ICB_DRY" = 1 ] && return 0
  v=$("$p/bin/clang++" --version | head -1)
  major=$(printf '%s\n' "$v" | sed -n 's/.*clang version \([0-9][0-9]*\)\..*/\1/p')
  if [ "$major" != "$ICUDA_LLVM_MAJOR" ]; then
    [ "${ICUDA_ALLOW_LLVM_MISMATCH:-0}" = 1 ] || icb_die "LLVM major ${major:-?} ($v) is not the pinned $ICUDA_LLVM_MAJOR; set ICUDA_ALLOW_LLVM_MISMATCH=1 to build anyway"
    icb_log "WARNING: LLVM major $major, pinned $ICUDA_LLVM_MAJOR (ICUDA_ALLOW_LLVM_MISMATCH=1)"
  fi
  ICB_LLVM_VERSION=$v
}

icb_sha256() { shasum -a 256 < "$1" | cut -c1-64; }

# A llama.cpp checkout at the pinned commit with no local edits (L19), or refused.
icb_check_llama() {
  local d=$1 head
  [ -d "$d" ] || icb_die "no llama.cpp checkout at $d"
  [ "$ICB_DRY" = 1 ] && return 0
  head=$(git -C "$d" rev-parse HEAD 2>/dev/null) || icb_die "$d is not a git checkout"
  [ "$head" = "$ICUDA_LLAMA_COMMIT" ] || icb_die "$d is at $head, not the pinned $ICUDA_LLAMA_COMMIT"
  if [ -n "$(git -C "$d" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    [ "${ICUDA_ALLOW_DIRTY:-0}" = 1 ] || icb_die "$d has local edits; a build of it would carry the pinned commit's name (set ICUDA_ALLOW_DIRTY=1 to build it as -dirty)"
    ICB_LLAMA_DIRTY=-dirty
  fi
}

# The build-id record written beside every output (H6: the digest is part of the build's identity).
icb_build_info() {
  printf 'icuda %s\n' "$(git -C "$ICB_ROOT" describe --always --dirty 2>/dev/null || echo nogit)"
  printf 'cuda_image %s pinned=%s\n' "$ICB_IMAGE" "$ICB_PINNED"
  printf 'cuda_image_id %s\n' "${ICUDA_CUDA_IMAGE_ID:-}"
  printf 'llama.cpp %s%s\n' "$ICUDA_LLAMA_COMMIT" "${ICB_LLAMA_DIRTY:-}"
  printf 'llvm %s\n' "${ICB_LLVM_VERSION:-unknown}"
  printf 'arch %s (nvcc %s)\n' "${ICB_ARCH:-}" "${ICB_TINYCC_ARCH:-}"
}
