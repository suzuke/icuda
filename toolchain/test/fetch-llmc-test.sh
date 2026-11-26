#!/bin/bash
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
T=$(mktemp -d "/private/tmp/fetch-llmc-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; fi; }
g() { git -c user.name=t -c user.email=t@t -c commit.gpgsign=false "$@"; }
mkdir -p "$T/repo/toolchain" "$T/repo/third_party" "$T/src"
cp "$R/toolchain/fetch-llmc.sh" "$R/toolchain/lib.sh" "$R/toolchain/pins.env" "$T/repo/toolchain/"
g -C "$T/src" init -q
printf 'one\n' > "$T/src/train_gpt2_fp32.cu"; g -C "$T/src" add -A; g -C "$T/src" commit -qm one
pin=$(git -C "$T/src" rev-parse HEAD)
printf 'two\n' > "$T/src/train_gpt2_fp32.cu"; g -C "$T/src" commit -qam two
other=$(git -C "$T/src" rev-parse HEAD)
sed -i '' "s/^ICUDA_LLMC_COMMIT=.*/ICUDA_LLMC_COMMIT=$pin/" "$T/repo/toolchain/pins.env"
check 'grep -qx "ICUDA_LLMC_COMMIT=$pin" "$T/repo/toolchain/pins.env"' "the test pins its own fixture commit"
dest=$T/repo/third_party/llm.c

bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" >"$T/out" 2>&1; rc=$?
check '[ "$rc" = 0 ] && [ "$(git -C "$dest" rev-parse HEAD)" = "$pin" ] && [ -z "$(git -C "$dest" status --porcelain)" ] && [ "$(cat "$dest/train_gpt2_fp32.cu")" = one ]' \
  "a new clone lands on the pinned commit, clean, not on the source's newer HEAD (rc $rc)"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" >"$T/again" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "already pinned and clean" "$T/again"' "a second run keeps the pinned clean checkout"
printf 'edit\n' >> "$dest/train_gpt2_fp32.cu"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" >"$T/dirty" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "is dirty" "$T/dirty" && grep -q edit "$dest/train_gpt2_fp32.cu"' "a dirty checkout is refused and left as it is"
git -C "$dest" checkout -q -- . && git -C "$dest" checkout -q --detach "$other"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" >"$T/moved" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "not pinned $pin" "$T/moved" && [ "$(git -C "$dest" rev-parse HEAD)" = "$other" ]' "a checkout at another commit is refused, not moved"
mkdir -p "$T/repo/third_party/plain"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" --dest "$T/repo/third_party/plain" >"$T/plain" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "exists but is not a git checkout" "$T/plain"' "an existing directory that is not a checkout is refused"
bash "$T/repo/toolchain/fetch-llmc.sh" --bogus >"$T/arg" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "unknown argument" "$T/arg"' "an unknown argument is refused"

escape="$T/repo/third_party/../../escaped"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" --dest "$escape" >"$T/esc" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ ! -e "$escape" ] && grep -q "inside .*third_party" "$T/esc"' "--dest cannot escape third_party through .."
mkdir -p "$T/repo/third_party/x" "$T/outside"
ln -s "$T/outside" "$T/repo/third_party/sub"
for suffix in .. x/.. sub; do
  bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" --dest "$T/repo/third_party/$suffix" >"$T/path.log" 2>&1; rc=$?
  check '[ "$rc" != 0 ] && grep -q "inside .*third_party" "$T/path.log" && [ -z "$(ls -A "$T/outside")" ]' "reject third_party/$suffix"
done
ln -s "$T/absent" "$T/repo/third_party/dangling"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" --dest "$T/repo/third_party/dangling" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ -L "$T/repo/third_party/dangling" ] && [ ! -e "$T/absent" ] && grep -q "inside .*third_party" "$T/path.log"' "refuse a dangling destination symlink"
mv "$T/repo/third_party" "$T/saved-third-party"
ln -s "$T/outside" "$T/repo/third_party"
bash "$T/repo/toolchain/fetch-llmc.sh" --from "$T/src" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "inside .*third_party" "$T/path.log" && [ -z "$(ls -A "$T/outside")" ]' "refuse a symlinked third_party root"
printf 'fetch-llmc-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
