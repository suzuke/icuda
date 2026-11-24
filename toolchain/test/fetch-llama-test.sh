#!/bin/bash
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
T=$(mktemp -d "/private/tmp/fetch-llama-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; fi; }
mkdir -p "$T/repo/toolchain" "$T/repo/third_party"
cp "$R/toolchain/fetch-llama.sh" "$R/toolchain/lib.sh" "$R/toolchain/pins.env" "$T/repo/toolchain/"
escape="$T/repo/third_party/../../escaped"
bash "$T/repo/toolchain/fetch-llama.sh" --from "$R" --dest "$escape" >"$T/out" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ ! -e "$escape" ] && grep -q "inside .*third_party" "$T/out"' "--dest cannot escape third_party through .."
mkdir -p "$T/repo/third_party/x" "$T/outside"
ln -s "$T/outside" "$T/repo/third_party/sub"
for suffix in .. x/.. sub .; do
  dest="$T/repo/third_party/$suffix"
  bash "$T/repo/toolchain/fetch-llama.sh" --from "$R" --dest "$dest" >"$T/path.log" 2>&1; rc=$?
  if [ "$suffix" = . ]; then
    check 'grep -q "exists but is not a git checkout" "$T/path.log"' "accept third_party/. at containment gate"
  else
    check '[ "$rc" != 0 ] && grep -q "inside .*third_party" "$T/path.log"' "reject third_party/$suffix"
  fi
done
ln -s "$T/absent" "$T/repo/third_party/dangling"
bash "$T/repo/toolchain/fetch-llama.sh" --from "$R" --dest "$T/repo/third_party/dangling" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ -L "$T/repo/third_party/dangling" ] && [ ! -e "$T/absent" ] && grep -q "inside .*third_party" "$T/path.log"' "refuse a dangling destination symlink"
mv "$T/repo/third_party" "$T/saved-third-party"
ln -s "$T/outside" "$T/repo/third_party"
bash "$T/repo/toolchain/fetch-llama.sh" --from "$R" --dest "$T/repo/third_party" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "inside .*third_party" "$T/path.log" && [ -z "$(ls -A "$T/outside")" ]' "refuse a symlinked third_party root"
printf 'fetch-llama-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
