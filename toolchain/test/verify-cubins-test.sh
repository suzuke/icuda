#!/bin/bash
# toolchain/test/verify-cubins-test.sh - verify-cubins.sh must refuse a bad manifest or a path that leaves the tree.
# New file. Cases from the verifier's review of f314381: duplicate rows, '..' and absolute paths, a symlinked parent.
# Usage: verify-cubins-test.sh [<directory holding verify-cubins.sh, lib.sh and pins.env>]   (default: toolchain/)
# Runs on synthetic files in a mktemp -d directory; touches nothing else. Prints "N checks run, F failed".
set -u
case "${1:-}" in -h|--help) sed -n '/^# [a-z]*\//,/^set -u/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0;; esac
tool=${1:-$(cd "$(dirname "$0")/.." && pwd -P)}
[ -x "$tool/verify-cubins.sh" ] || { echo "no $tool/verify-cubins.sh" >&2; exit 2; }
T=$(mktemp -d "${TMPDIR:-/tmp}/vc-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
mkdir -p "$T/root/a" "$T/elsewhere"
printf 'cubin-one' > "$T/root/a/x.cubin"; printf 'cubin-two' > "$T/root/a/y.cubin"
printf 'outside' > "$T/outside.cubin"; printf 'planted' > "$T/elsewhere/z.cubin"
ln -s "$T/elsewhere" "$T/root/b"
Z=0000000000000000000000000000000000000000000000000000000000000000
row() { # row <manifest path> <file whose hash and size it records>
  printf '%s\tsm_86\t%s\t%s\tyes\tsrc.cu\t%s\t-cubin\treproduced\n' "$1" "$(shasum -a 256 < "$2" | cut -c1-64)" "$(wc -c < "$2" | tr -d ' ')" "$Z"
}
n=0 f=0
check() { # check <name> <expect: pass|fail> <keyword the output must contain> <manifest lines...>
  local name=$1 want=$2 key=$3 m=$T/$1.manifest out rc; shift 3
  printf '# test manifest\n' > "$m"; printf '%s\n' "$@" >> "$m"
  out=$("$tool/verify-cubins.sh" --root "$T/root" --manifest "$m" 2>&1); rc=$?
  n=$((n + 1))
  if { [ "$want" = pass ] && [ "$rc" -eq 0 ]; } || { [ "$want" = fail ] && [ "$rc" -ne 0 ]; }; then
    case "$out" in *"$key"*) echo "PASS  $name"; return;; esac
  fi
  f=$((f + 1)); echo "FAIL  $name (want $want with '$key'; rc=$rc)"; printf '%s\n' "$out" | tail -2 | sed 's/^/      /'
}
X=$(row a/x.cubin "$T/root/a/x.cubin"); Y=$(row a/y.cubin "$T/root/a/y.cubin")
check control       pass "2 of 2 cubins match"  "$X" "$Y"
check dup_row       fail "more than once"       "$X" "$Y" "$X"
check dup_path      fail "more than once"       "$X" "$Y" "$(row a/x.cubin "$T/root/a/y.cubin")"
check dotdot        fail "bad path"             "$X" "$(row ../outside.cubin "$T/outside.cubin")"
check dotdot_inner  fail "bad path"             "$X" "$(row a/../a/y.cubin "$T/root/a/y.cubin")"
check dot           fail "bad path"             "$X" "$(row a/./y.cubin "$T/root/a/y.cubin")"
check absolute      fail "bad path"             "$X" "$(row "$T/outside.cubin" "$T/outside.cubin")"
check symlink_dir   fail "SYMLINK"              "$X" "$(row b/z.cubin "$T/elsewhere/z.cubin")"
check empty         fail "no rows"
echo "verify-cubins-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
