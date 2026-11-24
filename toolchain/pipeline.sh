#!/bin/bash


# Origin: macuda setup.sh @ 4dfe821 (deps' CUDA headers, llama, cuda, link).
set -euo pipefail
. "$(dirname "$0")/lib.sh"
usage() { sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; }
arch=${ICUDA_ARCH:-} llama="" build="" jobs=8 steps=() dry=()
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1; dry=(--dry-run);;
    --arch) arch=${2:?}; shift;;
    --llama) llama=${2:?}; shift;;
    --build) build=${2:?}; shift;;
    --jobs) jobs=${2:?}; shift;;
    cubins|headers|llama|ggml|reg|link) steps+=("$1");;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
icb_arch "$arch"
[ -n "$llama" ] || icb_die "--llama is required"
[ -n "$build" ] || build=$llama/build-null
case "$build" in /*) ;; *) icb_die "--build must be an absolute path";; esac
[ "${#steps[@]}" -gt 0 ] || steps=(cubins headers llama ggml reg link)
icb_out
D=$ICB_DIR
step() { icb_log "== $*"; "$@" || icb_die "step failed (status $?): $(basename "$1")"; }
for s in "${steps[@]}"; do
  case "$s" in
    cubins)
      for a in $ICB_CUBIN_ARCHES; do step "$D/verify-cubins.sh" ${dry[@]+"${dry[@]}"} --arch "$a"; done;;
    headers) step "$D/fetch-cuda-headers.sh" ${dry[@]+"${dry[@]}"};;
    llama)   step "$D/llama.sh" ${dry[@]+"${dry[@]}"} --llama "$llama" --build "$build" --jobs "$jobs";;
    ggml)    step "$D/build-ggml-cuda.sh" ${dry[@]+"${dry[@]}"} --arch "$ICB_ARCH" --llama "$llama" --jobs "$jobs";;
    reg)     step "$D/build-backend-reg.sh" ${dry[@]+"${dry[@]}"} --llama-build "$build";;
    link)
      for t in 'tests test-backend-ops' 'examples/simple llama-simple' 'tools/server llama-server' 'tools/llama-bench llama-bench'; do
        step "$D/link-llama.sh" ${dry[@]+"${dry[@]}"} --arch "$ICB_ARCH" --llama-build "$build" \
          --target-dir "${t%% *}" --target "${t##* }" --out "$ICB_OUT/$ICB_ARCH/bin/${t##* }"
      done;;
  esac
done
icb_log "done: ${steps[*]} for $ICB_ARCH"
