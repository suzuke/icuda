#!/bin/bash
set -eu
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/plain" "$tmp/repo"
git init -q "$tmp/repo"
git -C "$tmp/repo" -c core.hooksPath=/dev/null -c user.name=Fixture -c user.email=fixture@example.invalid \
  -c commit.gpgsign=false commit -qm fixture --allow-empty
for source in "$tmp/plain" "$tmp/repo"; do
  mkdir -p "$source/cuda-shim/libtinycudart" "$source/cuda-shim/libtinynv"
done
n=0 f=0
for target in test-xport-red test-shim-red; do
  for source in '' "$tmp/absent" "$tmp/plain" "$tmp/repo"; do
    n=$((n+1))
    if "${MAKE:-make}" --no-print-directory -j1 "$target" MACUDA="$source" >"$tmp/output" 2>&1 ||
       ! grep -Fq 'set MACUDA=/path/to/macuda to a local checkout containing pinned commit' "$tmp/output"; then
      cat "$tmp/output"
      echo "FAIL: $target must refuse MACUDA='$source' with local recovery instructions"
      f=$((f+1))
    fi
  done
done
printf 'macuda-pin-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
