#!/bin/bash
# toolchain/fetch-cuda-headers.sh - copy the CUDA Toolkit headers the host compile needs out of the pinned CUDA image into
# <out>/cuda-13 (include/, version.txt). They are NVIDIA's (CUDA Toolkit EULA) and never enter the repository.
# Origin: macuda cuda-shim/build/fetch-cuda-headers.sh @ 4dfe821. Audit E/F row "build/fetch-cuda-headers.sh": fix (H6, L17).
# Changes:
#   H6   the image is toolchain/pins.env's repo@digest, present locally (never pulled), run with --pull=never
#   L17  the container runs as the calling user (--user), not root, with --network=none; the copy lands in a mktemp -d
#        staging directory and is renamed into place only when complete, so a partial tree never passes the presence
#        check and a re-run cannot nest include/include; version.txt states the image's real CUDA version (macuda
#        wrote 12.8 next to 13.0 headers). ICUDA_CLANG_CUDA_VERSION overrides what clang is told, and is recorded.
#   the CUDA_INCLUDE_SRC (local toolkit) and TINYCC_HOST (ssh) sources are gone: neither is the pinned image
#   the tree records the image it came from (.image); a tree from another image is replaced, not reused
# Usage: fetch-cuda-headers.sh [--dry-run]
set -euo pipefail
. "$(dirname "$0")/lib.sh"

force=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    -h|--help) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
    --dry-run) ICB_DRY=1;;
    --force) force=1;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
icb_image; icb_runtime; icb_check_image
icb_out
DEST=$ICB_OUT/cuda-13
if [ "$force" = 0 ] && [ "$ICB_DRY" != 1 ] && [ -f "$DEST/.image" ] && [ "$(cat "$DEST/.image")" = "$ICB_IMAGE" ] && \
   [ -d "$DEST/bin" ] && [ -d "$DEST/include/crt" ] && [ -f "$DEST/include/cublas_v2.h" ] && [ -d "$DEST/include/cccl" ]; then
  icb_log "have $DEST/include (from $ICB_IMAGE)"; exit 0
fi

if [ "$ICB_DRY" = 1 ]; then stage='<mktemp -d>'; else
  stage=$(mktemp -d "$ICB_OUT/.cuda-13.XXXXXX")
  trap 'rm -rf -- "$stage"' EXIT
fi
icb_mountable "$stage"
# tar -h: /usr/local/cuda/include is a symlink to targets/<arch>-linux/include in these images (macuda's note)
icb_log "taking the CUDA headers out of $ICB_IMAGE with $ICB_RT (no GPU involved)"
# shellcheck disable=SC2016  # $CUDA_VERSION is the image's, expanded by the container's shell
icb_container -v "$stage:/dest" -- /bin/sh -c \
  'set -e; cd /usr/local/cuda; tar cfh - include | (cd /dest && tar xf -)
   printf "%s\n" "$CUDA_VERSION" > /dest/.cuda-version; /usr/local/cuda/bin/nvcc --version > /dest/.nvcc-version'
[ "$ICB_DRY" = 1 ] && { echo "+ then: write version.txt, .image; rename the staging directory to $DEST"; exit 0; }

[ -d "$stage/include/crt" ] && [ -f "$stage/include/cublas_v2.h" ] && [ -d "$stage/include/cccl" ] || \
  icb_die "the copy out of $ICB_IMAGE is incomplete (no include/crt, cublas_v2.h or cccl)"
# the image's own CUDA_VERSION (its ENV; these images ship no /usr/local/cuda/version.json)
real=$(head -1 "$stage/.cuda-version")
case "$real" in ''|*[!0-9.]*) icb_die "cannot read the image's CUDA_VERSION (got '$real')";; esac
[ "$real" = "${ICUDA_CUDA_VERSION:-$real}" ] || icb_die "image says CUDA $real, pins.env says ${ICUDA_CUDA_VERSION}"
clangv=${ICUDA_CLANG_CUDA_VERSION:-$real}
case "$clangv" in *[!0-9.]*|'') icb_die "ICUDA_CLANG_CUDA_VERSION must be a version number";; esac
printf 'CUDA Version %s\n' "$clangv" > "$stage/version.txt"
printf '{"cuda":{"name":"CUDA SDK","version":"%s"}}' "$clangv" > "$stage/version.json"
# clang's CUDA detection wants <cuda-path>/bin to exist (macuda made it too); nothing is put in it
mkdir -p "$stage/bin"
printf '%s\n' "$ICB_IMAGE" > "$stage/.image"
printf 'cuda %s; clang told %s\n' "$real" "$clangv" > "$stage/.versions"
if [ -e "$DEST" ]; then icb_rm_rf "$DEST"; fi
mv "$stage" "$DEST"; trap - EXIT
icb_log "CUDA $real headers at $DEST/include ($(find "$DEST/include" -maxdepth 1 | wc -l | tr -d ' ') entries; clang told $clangv)"
