#!/bin/bash
# toolchain/verify-cubins.sh - check GPU binaries against the manifests: the shim's committed cubins (toolchain/cubins.manifest)
# and, with --fatbins, ggml-cuda's per-TU fatbins (toolchain/ggml-cuda-sm_86.fatbins).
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

# A manifest path: relative, components of [A-Za-z0-9_.-] only, no empty, "." or ".." component (so no row can name
# a file outside the tree it is checked in).
check_relpath() {
  case "$1" in ''|/*|*/) return 1;; esac
  case "$1" in *[!A-Za-z0-9_./-]*) return 1;; esac
  case "/$1/" in *//*|*/./*|*/../*) return 1;; esac
}
# Every component below the (resolved) root must be a real directory or, for the last, a regular file: a symlink
# anywhere on the way would let the check read a file outside the root.
no_symlink_below() {
  local cur=$1 rest=$2 comp
  while [ -n "$rest" ]; do
    comp=${rest%%/*}; [ "$comp" = "$rest" ] && rest="" || rest=${rest#*/}
    cur=$cur/$comp
    [ -L "$cur" ] && { printf '%s\n' "$cur"; return 1; }
  done
  return 0
}

if [ -n "$fatdir" ]; then
  [ "$ICB_DRY" = 1 ] && { echo "+ compare every fatbin in $fatdir with $fman"; exit 0; }
  [ -d "$fatdir" ] && [ -f "$fman" ] || icb_die "need a directory ($fatdir) and a manifest ($fman)"
  n=0 bad=0 status="" seen="$T"
  while IFS="$T" read -r sum bytes tu st; do
    case "$sum" in ''|'#'*) continue;; esac
    check_relpath "$tu" || icb_die "$fman: bad TU path '$tu'"
    b=$(basename "$tu" .cu); f=$fatdir/$b.fatbin
    case "$seen" in *"$T$b$T"*) icb_die "$fman: TU $b is listed twice";; esac
    seen="$seen$b$T"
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
else
  [ -d "$root" ] || icb_die "no directory $root (pass --root or set ICUDA_MACUDA_DIR)"
  root=$(cd "$root" && pwd -P)   # the root itself may be reached through a symlink; nothing below it may
fi
# the whole manifest is checked before any file is: every row well-formed, every path listed once
seen="$T" rows=0
while IFS="$T" read -r path a sum bytes _first _src _srcsum _args st; do
  case "$path" in ''|'#'*) continue;; esac
  [ -n "$st" ] || icb_die "$man: malformed row for $path (9 tab-separated columns expected)"
  check_relpath "$path" || icb_die "$man: bad path '$path' (absolute, '.', '..', empty component or odd characters)"
  case "$a" in sm_86|sm_120) ;; *) icb_die "$man: $path has unknown arch '$a'";; esac
  case "$sum" in *[!0-9a-f]*) icb_die "$man: $path has a malformed sha256";; esac
  [ ${#sum} -eq 64 ] || icb_die "$man: $path has a malformed sha256"
  case "$bytes" in ''|*[!0-9]*) icb_die "$man: $path has a malformed size";; esac
  case "$seen" in *"$T$path$T"*) icb_die "$man: $path is listed more than once";; esac
  seen="$seen$path$T"; rows=$((rows + 1))
done < "$man"
[ "$rows" -gt 0 ] || icb_die "no rows in $man: nothing was verified"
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
    if ! link=$(no_symlink_below "$root" "$path"); then echo "SYMLINK  $link (on the way to $path)"; bad=$((bad + 1)); continue; fi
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
