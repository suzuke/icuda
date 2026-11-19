#!/bin/bash
# test/make-clean-test.sh - `make clean` removes the output directory $(B) and nothing else, and refuses a B that is
# empty, ".", "..", absolute, outside the tree, or holds tracked files.
# Runs the Makefile's clean target in a DECOY tree (mktemp -d: a git repo holding a copy of the Makefile and .gitignore,
# plus decoy build/, build-asan/, models/, logs/, third_party/ and a tracked src/), never in this checkout.
# Usage: make-clean-test.sh [<tree holding Makefile and .gitignore>]   (default: this checkout)
# Prints "N checks run, F failed".
set -u
case "${1:-}" in -h|--help) sed -n '/^# [a-z]*\//,/^set -u/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0;; esac
src=${1:-$(cd "$(dirname "$0")/.." && pwd -P)}
[ -f "$src/Makefile" ] || { echo "no Makefile in $src" >&2; exit 2; }
T=$(mktemp -d "${TMPDIR:-/tmp}/clean-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0 f=0
decoy() {
  rm -rf -- "$T/d" "$T/outside"
  mkdir -p "$T/d" "$T/outside" && cp "$src/Makefile" "$src/.gitignore" "$T/d/" || exit 2
  (cd "$T/d" && git init -q && mkdir -p src build/tsan build-asan models logs third_party &&
   echo keep > src/keep.c && git add Makefile .gitignore src/keep.c &&
   git -c user.name=t -c user.email=t@example.invalid commit -q -m decoy) || exit 2
  for p in build/icudad build/tsan/x build-asan/y models/m.gguf logs/l.log third_party/t.tar src/keep.c outside/o; do
    case $p in outside/*) echo x > "$T/$p";; *) echo x > "$T/d/$p";; esac
  done
}
present() { [ -e "$T/d/$1" ] || [ -e "$T/$1" ]; }
check() { # check <name> <expect ok|refused> <B or -> <paths that must remain...> -- <paths that must be gone...>
  local name=$1 want=$2 b=$3 rc bad=""; shift 3
  decoy
  if [ "$b" = - ]; then make -s -C "$T/d" clean >"$T/out" 2>&1; rc=$?
  else make -s -C "$T/d" clean "B=$b" >"$T/out" 2>&1; rc=$?; fi
  [ "$want" = ok ] && [ "$rc" -ne 0 ] && bad="$bad exit=$rc"
  [ "$want" = refused ] && [ "$rc" -eq 0 ] && bad="$bad exit=0"
  local gone=0 p
  for p in "$@"; do
    if [ "$p" = -- ]; then gone=1; continue; fi
    if [ "$gone" = 0 ]; then present "$p" || bad="$bad deleted:$p"; else present "$p" && bad="$bad kept:$p"; fi
  done
  n=$((n + 1))
  if [ -z "$bad" ]; then echo "PASS  $name"; else f=$((f + 1)); echo "FAIL  $name:$bad"; sed 's/^/      /' "$T/out" | tail -2; fi
}
ALL="build-asan/y models/m.gguf logs/l.log third_party/t.tar src/keep.c outside/o"
# shellcheck disable=SC2086  # $ALL is a fixed list of plain relative paths, split on purpose
{
check default        ok      -          $ALL -- build/icudad build/tsan/x
check empty          refused ''         $ALL build/icudad
check dot            refused .          $ALL build/icudad
check dotdot         refused ..         $ALL build/icudad
check up_and_out     refused ../outside $ALL build/icudad
check absolute       refused "$T/outside" $ALL build/icudad
check tracked        refused src        $ALL build/icudad
check build_asan     ok      build-asan models/m.gguf logs/l.log third_party/t.tar src/keep.c build/icudad -- build-asan/y
}
echo "make-clean-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
