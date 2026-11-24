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
# The archive must use the requested pin even when HEAD has moved on.
for dir in include libtinycudart libtinycublas libtinynv; do
  mkdir -p "$tmp/repo/cuda-shim/$dir"
  printf 'pinned\n' > "$tmp/repo/cuda-shim/$dir/content"
done
git -C "$tmp/repo" add cuda-shim
git -C "$tmp/repo" -c core.hooksPath=/dev/null -c user.name=Fixture -c user.email=fixture@example.invalid -c commit.gpgsign=false commit -qm pin
pin=$(git -C "$tmp/repo" rev-parse HEAD)
printf 'head\n' > "$tmp/repo/cuda-shim/include/content"
git -C "$tmp/repo" -c core.hooksPath=/dev/null -c user.name=Fixture -c user.email=fixture@example.invalid -c commit.gpgsign=false commit -qam head
stamp="$tmp/build/macuda-$(printf '%.12s' "$pin")/.archived"
n=$((n+1))
if "${MAKE:-make}" --no-print-directory -j1 "$stamp" B="$tmp/build" MACUDA="$tmp/repo" MACUDA_PIN="$pin" >"$tmp/output" 2>&1 && [ "$(cat "${stamp%/.archived}/cuda-shim/include/content")" = pinned ]; then
  echo 'PASS: archive uses pin'
else
  cat "$tmp/output"; echo 'FAIL: archive uses pin'; f=$((f+1))
fi
printf 'macuda-pin-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
