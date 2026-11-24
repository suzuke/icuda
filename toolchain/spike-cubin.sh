#!/bin/bash


# Origin: macuda cuda-shim/build/spike-cubin.sh @ 4dfe821.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
pos=()
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
    --dry-run) ICB_DRY=1;;
    -*) icb_die "unknown option: $1";;
    *) pos+=("$1");;
  esac
  shift
done
[ "${#pos[@]}" -eq 3 ] || icb_die "usage: spike-cubin.sh <kernel.cu> <sm_XX> <out.cubin> [--dry-run]"
src=${pos[0]} arch=${pos[1]} out=${pos[2]}
case "$arch" in sm_86|sm_90|sm_120|sm_120a) ;; *) icb_die "arch $arch is not one of sm_86 sm_90 sm_120 sm_120a";; esac
icb_not_root
[ "$ICB_DRY" = 1 ] || [ -f "$src" ] || icb_die "$src does not exist"
absdir() { if [ -d "$1" ]; then (cd "$1" && pwd -P); else printf '%s\n' "$1"; fi; }
dir=$(absdir "$(dirname "$src")"); base=$(basename "$src"); odir=$(absdir "$(dirname "$out")")
icb_mountable "$dir"
icb_image; icb_runtime; icb_check_image
if [ "$ICB_DRY" = 1 ]; then stage='<mktemp -d>'; else
  stage=$(mktemp -d "$odir/.spike-cubin.XXXXXX"); trap 'rm -rf -- "$stage"' EXIT
fi
icb_mountable "$stage"

icb_container -v "$dir:/s:ro" -v "$stage:/o" -- /usr/local/cuda/bin/nvcc -cubin "-arch=$arch" -I/s -o /o/out.cubin "/s/$base"
[ "$ICB_DRY" = 1 ] && exit 0
[ "$(od -An -tx1 -N4 "$stage/out.cubin" 2>/dev/null | tr -d ' \n')" = 7f454c46 ] || icb_die "$arch compile of $src produced no ELF"
mv -f "$stage/out.cubin" "$out"
icb_log "$out ($(wc -c < "$out" | tr -d ' ') bytes, $arch, $ICB_IMAGE)"
