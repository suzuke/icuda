#!/bin/bash
# build/verify-cubins.sh - check GPU binaries against the manifests: the shim's committed cubins (build/cubins.manifest)
# and, with --fatbins, ggml-cuda's per-TU fatbins (build/ggml-cuda-sm_86.fatbins).
# New file (no macuda origin). Audit E/F M15: "commit a SHA256SUMS file" and "build checks: cubin SHA256SUMS match".
# Fails on a hash or size mismatch, on a missing file, on a symlink at a listed path, and when no row was checked.
#
# Usage:
#   verify-cubins.sh [--arch sm_86|sm_120|all] [--root <dir>]       files on disk, <dir>/<path> (default: ../macuda
#                                                                    beside this repository, or ICUDA_MACUDA_DIR)
#   verify-cubins.sh [--arch ...] --git <repo> [--commit <rev>]      blobs in git (default rev: pins.env ICUDA_MACUDA_COMMIT)
#   verify-cubins.sh --fatbins <dir> [--fatbin-manifest <file>]      <dir>/<base>.fatbin or <dir>/tinycc_<base>.fatbin
#   --manifest <file>   another cubin manifest (same columns)
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; }
arch=all root="" repo="" rev="" fatdir=""
man=$ICB_DIR/cubins.manifest fman=$ICB_DIR/ggml-cuda-sm_86.fatbins
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1;;
    --arch) arch=${2:?}; shift;;
    --root) root=${2:?}; shift;;
    --git) repo=${2:?}; shift;;
    --commit) rev=${2:?}; shift;;
    --manifest) man=${2:?}; shift;;
    --fatbins) fatdir=${2:?}; shift;;
    --fatbin-manifest) fman=${2:?}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
case "$arch" in sm_86|sm_120|all) ;; *) icb_die "--arch must be sm_86, sm_120 or all";; esac
icb_load_pins
T=$(printf '\t')

if [ -n "$fatdir" ]; then
  [ "$ICB_DRY" = 1 ] && { echo "+ compare every fatbin in $fatdir with $fman"; exit 0; }
  [ -d "$fatdir" ] && [ -f "$fman" ] || icb_die "need a directory ($fatdir) and a manifest ($fman)"
  n=0 bad=0 status=""
  while IFS="$T" read -r sum bytes tu st; do
    case "$sum" in ''|'#'*) continue;; esac
    b=$(basename "$tu" .cu); f=$fatdir/$b.fatbin
    [ -e "$f" ] || [ -L "$f" ] || f=$fatdir/tinycc_$b.fatbin
    n=$((n + 1)); status="$status$st
"
    if [ -L "$f" ]; then echo "SYMLINK  $f"; bad=$((bad + 1)); continue; fi
    if [ ! -f "$f" ]; then echo "MISSING  $tu"; bad=$((bad + 1)); continue; fi
    got=$(icb_sha256 "$f")
    if [ "$got" != "$sum" ] || [ "$(stat -f%z "$f")" != "$bytes" ]; then echo "DIFFERS  $tu  want $sum  got $got"; bad=$((bad + 1)); fi
  done < "$fman"
  [ "$n" -gt 0 ] || icb_die "no rows in $fman"
  extra=$(find "$fatdir" -maxdepth 1 -type f -name '*.fatbin' | wc -l | tr -d ' ')
  [ "$extra" -eq "$n" ] || { echo "COUNT    $extra fatbins in $fatdir, $n in the manifest"; bad=$((bad + 1)); }
  sts=$(printf '%b' "$status" | sort -u | tr '\n' ' ')
  [ "$bad" -eq 0 ] || icb_die "$bad of $n fatbins failed against $fman"
  note=""; case "$sts" in *observed-local*) note="; observed-local is a local build output, NOT provenance";; esac
  echo "verify-cubins: $n of $n fatbins match $fman (status: ${sts% }$note)"
  exit 0
fi

if [ -z "$repo" ] && [ -z "$root" ]; then root=${ICUDA_MACUDA_DIR:-$ICB_ROOT/../macuda}; fi
[ -z "$repo" ] || [ -z "$root" ] || icb_die "--root and --git are exclusive"
rev=${rev:-$ICUDA_MACUDA_COMMIT}
[ -f "$man" ] || icb_die "no manifest $man"
if [ "$ICB_DRY" = 1 ]; then echo "+ compare the $arch rows of $man with ${repo:+git $repo at $rev}${root:+files under $root}"; exit 0; fi
if [ -n "$repo" ]; then git -C "$repo" cat-file -e "$rev^{commit}" 2>/dev/null || icb_die "$repo has no commit $rev"
else [ -d "$root" ] || icb_die "no directory $root (pass --root or set ICUDA_MACUDA_DIR)"; fi
n=0 bad=0 reproduced=0
while IFS="$T" read -r path a sum bytes _first _src _srcsum _args st; do
  case "$path" in ''|'#'*) continue;; esac
  [ "$arch" = all ] || [ "$arch" = "$a" ] || continue
  [ -n "$st" ] || icb_die "malformed row for $path (9 tab-separated columns expected)"
  n=$((n + 1))
  if [ -n "$repo" ]; then
    mode=$(git -C "$repo" ls-tree "$rev" -- "$path" | cut -d' ' -f1)
    if [ -z "$mode" ]; then echo "MISSING  $path at $rev"; bad=$((bad + 1)); continue; fi
    if [ "$mode" = 120000 ]; then echo "SYMLINK  $path at $rev"; bad=$((bad + 1)); continue; fi
    got=$(git -C "$repo" cat-file blob "$rev:$path" | shasum -a 256 | cut -c1-64)
    size=$(git -C "$repo" cat-file -s "$rev:$path")
  else
    f=$root/$path
    if [ -L "$f" ]; then echo "SYMLINK  $f"; bad=$((bad + 1)); continue; fi
    if [ ! -f "$f" ]; then echo "MISSING  $f"; bad=$((bad + 1)); continue; fi
    got=$(icb_sha256 "$f"); size=$(stat -f%z "$f")
  fi
  if [ "$got" = "$sum" ] && [ "$size" = "$bytes" ]; then
    echo "ok       $path  $a  $sum  $st"
    [ "$st" = reproduced ] && reproduced=$((reproduced + 1))
  else
    echo "DIFFERS  $path  want $sum ($bytes bytes)  got $got ($size bytes)"; bad=$((bad + 1))
  fi
done < "$man"
[ "$n" -gt 0 ] || icb_die "no $arch rows in $man: nothing was verified"
[ "$bad" -eq 0 ] || icb_die "$bad of $n cubins failed against $man"
echo "verify-cubins: $n of $n cubins match $man (${repo:+git $repo @ ${rev:0:12}}${root:+$root}); $reproduced of them reproduced in the pinned image"
