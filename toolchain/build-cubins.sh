#!/bin/bash
# toolchain/build-cubins.sh - rebuild the shim's own kernels (toolchain/cubins.manifest) from their sources in the
# digest-pinned CUDA image and compare each result with the manifest's hash.
# Origin: macuda cuda-shim/libtinycublas/bf16-20260921/build-gemm-cubin.sh @ 4dfe821 (the only cubin rebuild recipe;
# it compared hashes on a remote box). Audit E/F row "bf16-20260921/build-gemm-cubin.sh": keep as the basis for M15,
# moved into the pinned container (H6). Generalised to every manifest row.
# Each source must have the manifest's source_sha256, or it is refused (a different source cannot vouch for the cubin).
# Each build runs in a fresh mktemp -d: the source is copied in and mounted read-only, the output directory is the only
# writable mount; --network=none, --pull=never, --user. --twice builds every row twice and requires identical bytes.
# Writes the rebuilt cubins to <out>/cubins/<arch>/; never touches the source tree. Exits 1 if any row differs.
#
# Usage: build-cubins.sh --src <macuda root> [--arch sm_86|sm_120|all] [--twice] [--manifest <file>] [--dry-run]
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; }
src="" arch=sm_86 twice=0 man=$ICB_DIR/cubins.manifest
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1;;
    --src) src=${2:?}; shift;;
    --arch) arch=${2:?}; shift;;
    --twice) twice=1;;
    --manifest) man=${2:?}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
case "$arch" in sm_86|sm_120|all) ;; *) icb_die "--arch must be sm_86, sm_120 or all";; esac
[ -n "$src" ] || src=${ICUDA_MACUDA_DIR:-$ICB_ROOT/../macuda}
[ -d "$src" ] || icb_die "no source tree $src (pass --src)"
src=$(cd "$src" && pwd -P)
icb_not_root
icb_image; icb_runtime; icb_check_image
icb_out
T=$(printf '\t')

n=0 same=0 diff=0
while IFS="$T" read -r path a sum _bytes _first srcpath srcsum args st; do
  case "$path" in ''|'#'*) continue;; esac
  [ "$arch" = all ] || [ "$arch" = "$a" ] || continue
  [ -n "$st" ] || icb_die "malformed row for $path"
  case "$a" in sm_86|sm_120) ;; *) icb_die "row $path: unknown arch $a";; esac
  case "/$srcpath/" in */../*) icb_die "row $path: source path with ..";; esac
  read -r -a nv <<< "$args"
  for t in "${nv[@]}"; do case "$t" in *[!A-Za-z0-9_=,.-]*) icb_die "row $path: nvcc argument '$t' has unexpected characters";; esac; done
  n=$((n + 1))
  name=$(basename "$path"); sb=$(basename "$srcpath")
  dest=$ICB_OUT/cubins/$a/$name
  if [ "$ICB_DRY" = 1 ]; then
    icb_container -v "<stage>/s:/s:ro" -v "<stage>/o:/o" -- /usr/local/cuda/bin/nvcc "${nv[@]}" -o "/o/$name" "/s/$sb"
    echo "+ expect sha256 $sum -> $dest"; continue
  fi
  [ -f "$src/$srcpath" ] && [ ! -L "$src/$srcpath" ] || icb_die "no source file $src/$srcpath"
  [ "$(icb_sha256 "$src/$srcpath")" = "$srcsum" ] || icb_die "$srcpath does not have the manifest's sha256 $srcsum"
  mkdir -p "$ICB_OUT/cubins/$a"
  got=() rounds=1; [ "$twice" = 1 ] && rounds=2
  for _ in $(seq 1 "$rounds"); do
    stage=$(mktemp -d "$ICB_OUT/cubins/.stage.XXXXXX")
    mkdir "$stage/s" "$stage/o"; cp "$src/$srcpath" "$stage/s/$sb"; chmod a-w "$stage/s/$sb"
    icb_mountable "$stage"
    if ! icb_container -v "$stage/s:/s:ro" -v "$stage/o:/o" -- /usr/local/cuda/bin/nvcc "${nv[@]}" -o "/o/$name" "/s/$sb" >&2; then
      icb_rm_rf "$stage"; icb_die "nvcc failed for $path"
    fi
    [ "$(od -An -tx1 -N4 "$stage/o/$name" 2>/dev/null | tr -d ' \n')" = 7f454c46 ] || { icb_rm_rf "$stage"; icb_die "nvcc produced no ELF for $path"; }
    got+=("$(icb_sha256 "$stage/o/$name")")
    mv -f "$stage/o/$name" "$dest"; icb_rm_rf "$stage"
  done
  if [ "$rounds" = 2 ] && [ "${got[0]}" != "${got[1]}" ]; then
    echo "NOT-REPRODUCIBLE  $path  two builds differ: ${got[0]} ${got[1]}"; diff=$((diff + 1)); continue
  fi
  if [ "${got[0]}" = "$sum" ]; then echo "REPRODUCED  $path  $sum  (nvcc ${args})"; same=$((same + 1))
  else echo "DIFFERS     $path  manifest $sum  rebuilt ${got[0]}  (nvcc ${args})"; diff=$((diff + 1)); fi
done < "$man"
[ "$ICB_DRY" = 1 ] && exit 0
[ "$n" -gt 0 ] || icb_die "no $arch rows in $man"
tw=""; [ "$twice" = 1 ] && tw=" (each built twice)"
echo "build-cubins: $same of $n reproduced byte for byte in $ICB_IMAGE$tw; $diff differ"
[ "$diff" -eq 0 ]
