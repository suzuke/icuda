#!/bin/bash
# Fetch the pinned llama.cpp checkout.  --from makes the operation fully offline.
set -euo pipefail
. "$(dirname "$0")/lib.sh"

src=https://github.com/ggml-org/llama.cpp.git
dest=$ICB_ROOT/third_party/llama.cpp
while [ $# -gt 0 ]; do
  case "$1" in
    --from) src=${2:?--from needs a local git repository}; shift ;;
    --dest) dest=${2:?--dest needs a directory}; shift ;;
    -h|--help) echo "usage: toolchain/fetch-llama.sh [--from LOCAL_GIT_REPO] [--dest DIR]"; exit 0 ;;
    *) icb_die "unknown argument: $1" ;;
  esac
  shift
done
icb_not_root
icb_load_pins

# Canonicalize before the containment check. The destination's parent must already exist except for the standard
# third_party directory itself; this avoids creating anything until containment is proven.
mkdir -p "$ICB_ROOT/third_party"
parent=$(cd "$(dirname "$dest")" 2>/dev/null && pwd -P) || icb_die "destination parent does not exist: $(dirname "$dest")"
dest=$parent/$(basename "$dest")
case "$dest" in "$ICB_ROOT"/third_party/*) ;; *) icb_die "destination must be inside $ICB_ROOT/third_party" ;; esac

if [ -e "$dest" ]; then
  [ -d "$dest/.git" ] || icb_die "$dest exists but is not a git checkout"
  [ -z "$(git -C "$dest" status --porcelain)" ] || icb_die "$dest is dirty; refusing to replace or update it"
  got=$(git -C "$dest" rev-parse HEAD)
  [ "$got" = "$ICUDA_LLAMA_COMMIT" ] || icb_die "$dest is at $got, not pinned $ICUDA_LLAMA_COMMIT; refusing to update it"
  icb_log "llama.cpp already pinned and clean at $dest ($got)"
  exit 0
fi

mkdir -p "$(dirname "$dest")"
git clone --no-checkout "$src" "$dest"
git -C "$dest" checkout --detach "$ICUDA_LLAMA_COMMIT"
[ -z "$(git -C "$dest" status --porcelain)" ] || icb_die "new checkout is dirty"
icb_log "llama.cpp pinned at $dest ($ICUDA_LLAMA_COMMIT)"
