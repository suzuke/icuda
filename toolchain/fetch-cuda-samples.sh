#!/bin/bash
# New file (no macuda origin).
set -euo pipefail
. "$(dirname "$0")/lib.sh"

src=https://github.com/NVIDIA/cuda-samples.git
dest=$ICB_ROOT/third_party/cuda-samples
while [ $# -gt 0 ]; do
  case "$1" in
    --from) src=${2:?--from needs a local git repository}; shift ;;
    --dest) dest=${2:?--dest needs a directory}; shift ;;
    -h|--help) echo "usage: toolchain/fetch-cuda-samples.sh [--from LOCAL_GIT_REPO] [--dest DIR]"; exit 0 ;;
    *) icb_die "unknown argument: $1" ;;
  esac
  shift
done
icb_not_root
icb_load_pins
: "${ICUDA_CUDA_SAMPLES_COMMIT:?pins.env: ICUDA_CUDA_SAMPLES_COMMIT missing}" "${ICUDA_CUDA_SAMPLES_TAG:?pins.env: ICUDA_CUDA_SAMPLES_TAG missing}"

dest=$(icb_contained_dest third_party "$dest") || icb_die "destination must be inside $ICB_ROOT/third_party"

check_tag() {
  local t
  t=$(git -C "$dest" rev-parse -q --verify "refs/tags/$ICUDA_CUDA_SAMPLES_TAG^{commit}" 2>/dev/null) || return 0
  [ "$t" = "$ICUDA_CUDA_SAMPLES_COMMIT" ] || icb_die "tag $ICUDA_CUDA_SAMPLES_TAG in $dest is $t, not pinned $ICUDA_CUDA_SAMPLES_COMMIT"
}

if [ -e "$dest" ]; then
  [ -d "$dest/.git" ] || icb_die "$dest exists but is not a git checkout"
  [ -z "$(git -C "$dest" status --porcelain)" ] || icb_die "$dest is dirty; refusing to replace or update it"
  got=$(git -C "$dest" rev-parse HEAD)
  [ "$got" = "$ICUDA_CUDA_SAMPLES_COMMIT" ] || icb_die "$dest is at $got, not pinned $ICUDA_CUDA_SAMPLES_COMMIT; refusing to update it"
  check_tag
  icb_log "cuda-samples already pinned and clean at $dest ($ICUDA_CUDA_SAMPLES_TAG, $got)"
  exit 0
fi

mkdir -p "$(dirname "$dest")"
git clone --no-checkout "$src" "$dest"
git -C "$dest" checkout --detach "$ICUDA_CUDA_SAMPLES_COMMIT"
[ -z "$(git -C "$dest" status --porcelain)" ] || icb_die "new checkout is dirty"
check_tag
icb_log "cuda-samples pinned at $dest ($ICUDA_CUDA_SAMPLES_TAG, $ICUDA_CUDA_SAMPLES_COMMIT)"
