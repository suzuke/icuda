#!/bin/bash


# New file (no macuda origin).
set -u
src=$(cd "$(dirname "$0")/../.." && pwd -P)
T=$(mktemp -d "${TMPDIR:-/tmp}/mk-guard.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0 f=0
row() { n=$((n + 1)); if [ "$2" = 0 ]; then echo "PASS  $1"; else f=$((f + 1)); echo "FAIL  $1"; sed 's/^/      /' "$T/out" | tail -3; fi; }
copy() { rm -rf -- "$T/t"; mkdir -p "$T/t" && (cd "$src" && git ls-files -z | xargs -0 tar cf -) | (cd "$T/t" && tar xf -) || exit 2; }

copy
make -n -C "$T/t" all ${CUDA_INC:+CUDA_INC="$CUDA_INC"} > "$T/out" 2>&1; rc=$?
row "with shim/shim.mk, make all builds both archives" "$([ $rc = 0 ] && grep -q 'libicudart.a' "$T/out" && grep -q 'libicublas.a' "$T/out" && echo 0 || echo 1)"
rm -f -- "$T/t/shim/shim.mk"
make -n -C "$T/t" all ${CUDA_INC:+CUDA_INC="$CUDA_INC"} > "$T/out" 2>&1; rc=$?
row "without shim/shim.mk, make all fails and names it (exit $rc)" "$([ $rc != 0 ] && grep -q 'shim/shim.mk' "$T/out" && echo 0 || echo 1)"
make -n -C "$T/t" > "$T/out" 2>&1; rc=$?
row "without shim/shim.mk, plain make fails too (exit $rc)" "$([ $rc != 0 ] && echo 0 || echo 1)"
make -n -C "$T/t" clean > "$T/out" 2>&1; rc=$?
row "without shim/shim.mk, make clean still works (exit $rc)" "$([ $rc = 0 ] && echo 0 || echo 1)"
echo "makefile-guard: $n checks run, $f failed"
[ $f = 0 ]
