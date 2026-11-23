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
printf 'fetch-llama-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
