#!/bin/bash
# New file (no macuda origin).
set -euo pipefail
. "$(dirname "$0")/lib.sh"

src=https://github.com/leejet/stable-diffusion.cpp.git
dest=$ICB_ROOT/third_party/stable-diffusion.cpp
while [ $# -gt 0 ]; do
  case "$1" in
    --from) src=${2:?--from needs a local git repository}; shift ;;
    --dest) dest=${2:?--dest needs a directory}; shift ;;
    -h|--help) echo "usage: toolchain/fetch-sd.sh [--from LOCAL_GIT_REPO] [--dest DIR]"; exit 0 ;;
    *) icb_die "unknown argument: $1" ;;
  esac
  shift
done
icb_not_root
icb_load_pins

dest=$(icb_contained_dest third_party "$dest") || icb_die "destination must be inside $ICB_ROOT/third_party"

if [ -e "$dest" ] || [ -L "$dest" ]; then
  [ -d "$dest/.git" ] || icb_die "$dest exists but is not a git checkout"
  got=$(git -C "$dest" rev-parse HEAD)
  [ "$got" = "$ICUDA_SD_COMMIT" ] || icb_die "$dest is at $got, not pinned $ICUDA_SD_COMMIT; refusing to update it"
  icb_log "stable-diffusion.cpp already at the pin in $dest ($got); toolchain/sd.sh checks its ggml link and edits"
  exit 0
fi

mkdir -p "$(dirname "$dest")"
git clone --no-checkout "$src" "$dest"
git -C "$dest" checkout --detach "$ICUDA_SD_COMMIT"
[ -z "$(git -C "$dest" status --porcelain --ignore-submodules=all)" ] || icb_die "new checkout is dirty"
[ -d "$dest/ggml" ] && [ ! -L "$dest/ggml" ] && [ -z "$(ls -A "$dest/ggml")" ] || icb_die "$dest/ggml is not the empty submodule directory the pin leaves"
rmdir "$dest/ggml"
ln -s ../llama.cpp/ggml "$dest/ggml"
icb_log "stable-diffusion.cpp pinned at $dest ($ICUDA_SD_COMMIT), ggml -> ../llama.cpp/ggml (toolchain/fetch-llama.sh puts llama.cpp there)"
