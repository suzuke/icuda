#!/bin/bash
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
T=$(mktemp -d /private/tmp/fetch-model-test.XXXXXX) || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0 f=0
check() { n=$((n+1)); if eval "$1"; then :; else f=$((f+1)); echo "FAIL: $2"; fi; }
mkdir -p "$T/repo/toolchain/test" "$T/repo/models" "$T/src"
cp "$R/toolchain/fetch-model.sh" "$R/toolchain/lib.sh" "$R/toolchain/pins.env" "$T/repo/toolchain/"
printf 'fixture model bytes\n' > "$T/src/model"
sha=$(shasum -a 256 "$T/src/model" | cut -d' ' -f1); size=$(wc -c < "$T/src/model" | tr -d ' ')
E="ICUDA_TEST_MODEL_SHA256=$sha ICUDA_TEST_MODEL_SIZE=$size"
# A killed prior fetch leaves a partial behind. A recent partial may be active.
stale="$T/repo/models/.qwen2.5-0.5b-instruct-q8_0.gguf.part.stale1"
legacy="$T/repo/models/.part.stale2"
recent="$T/repo/models/.qwen2.5-0.5b-instruct-q8_0.gguf.part.recent"
touch -t 200001010000 "$stale" "$legacy"
touch "$recent"
env $E bash "$T/repo/toolchain/fetch-model.sh" --from "$T/src/model" >"$T/o" 2>&1; rc=$?
check '[ $rc = 0 ] && cmp "$T/src/model" "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"' "--from copies and verifies"
check '[ ! -e "$stale" ] && [ ! -e "$legacy" ] && [ -f "$recent" ] && grep -Fq "$stale" "$T/o" && grep -Fq "$legacy" "$T/o"' "remove and log stale partials, keeping recent ones"
check '[ "$(stat -f %Lp "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf")" = 644 ]' "installed model mode is 0644"
chmod 0600 "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"
env $E bash "$T/repo/toolchain/fetch-model.sh" >"$T/mode" 2>&1; rc=$?
check '[ "$rc" = 0 ] && [ "$(stat -f %Lp "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf")" = 644 ] && grep -q "mode.*0644" "$T/mode"' "repair and log existing model mode"
rm "$recent"
env $E bash "$T/repo/toolchain/fetch-model.sh" --verify >>"$T/o" 2>&1; rc=$?
check '[ $rc = 0 ]' "--verify accepts a good file"
printf bad > "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"
env $E bash "$T/repo/toolchain/fetch-model.sh" --from "$T/src/model" >"$T/bad" 2>&1; rc=$?
check '[ $rc != 0 ] && [ "$(cat "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf")" = bad ] && grep -q "move it away" "$T/bad"' "bad existing file is refused and not overwritten"
rm "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"
env $E ICUDA_TEST_MODEL_URL="file://$T/src/model" bash "$T/repo/toolchain/fetch-model.sh" >"$T/url" 2>&1; rc=$?
check '[ $rc = 0 ] && cmp "$T/src/model" "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"' "file:// test download succeeds"
rm "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf"
env $E ICUDA_TEST_MODEL_URL="file://$T/src/missing" bash "$T/repo/toolchain/fetch-model.sh" >"$T/fail" 2>&1; rc=$?
check '[ $rc != 0 ] && [ ! -e "$T/repo/models/qwen2.5-0.5b-instruct-q8_0.gguf" ] && ! find "$T/repo/models" -name "*.part.*" | grep -q .' "failed download leaves no final or part file"
env $E bash "$T/repo/toolchain/fetch-model.sh" --verify >"$T/missing" 2>&1; rc=$?
check '[ $rc != 0 ] && grep -q "model missing" "$T/missing"' "--verify refuses a missing file"
escape="$T/repo/models/../escape"
env $E bash "$T/repo/toolchain/fetch-model.sh" --dest "$escape" --verify >"$T/escape" 2>&1; rc=$?
check '[ $rc != 0 ] && [ ! -e "$escape" ] && grep -q "inside .*models" "$T/escape"' "--dest cannot escape models"
mkdir -p "$T/repo/models/x" "$T/outside"
ln -s "$T/outside" "$T/repo/models/sub"
for suffix in .. x/.. sub .; do
  dest="$T/repo/models/$suffix"
  env $E bash "$T/repo/toolchain/fetch-model.sh" --from "$T/src/model" --dest "$dest" >"$T/path.log" 2>&1; rc=$?
  if [ "$suffix" = . ]; then
    check '[ "$rc" = 0 ] && cmp "$T/src/model" "$dest/qwen2.5-0.5b-instruct-q8_0.gguf"' "accept models/."
  else
    check '[ "$rc" != 0 ] && grep -q "inside .*models" "$T/path.log"' "reject models/$suffix"
  fi
done
for gate in url-sha url-size copy-sha; do
  dest="$T/repo/models/$gate"
  want_sha=$sha want_size=$size
  args=()
  url="file://$T/src/model"
  case "$gate" in
    url-size) want_size=$((size+1));;
    *) want_sha=$(printf '%064d' 0);;
  esac
  [ "$gate" != copy-sha ] || args=(--from "$T/src/model")
  ICUDA_TEST_MODEL_URL="$url" ICUDA_TEST_MODEL_SHA256="$want_sha" ICUDA_TEST_MODEL_SIZE="$want_size" \
    bash "$T/repo/toolchain/fetch-model.sh" --dest "$dest" ${args[@]+"${args[@]}"} >"$T/gate.log" 2>&1; rc=$?
  check '[ "$rc" != 0 ] && [ -d "$dest" ] && [ -z "$(ls -A "$dest")" ]' "$gate rejects bytes and cleans staging"
done
ln -s "$T/absent" "$T/repo/models/dangling"
env $E bash "$T/repo/toolchain/fetch-model.sh" --from "$T/src/model" --dest "$T/repo/models/dangling" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && [ -L "$T/repo/models/dangling" ] && [ ! -e "$T/absent" ] && grep -q "inside .*models" "$T/path.log"' "refuse a dangling destination symlink"
mv "$T/repo/models" "$T/saved-models"
ln -s "$T/outside" "$T/repo/models"
env $E bash "$T/repo/toolchain/fetch-model.sh" --from "$T/src/model" >"$T/path.log" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "inside .*models" "$T/path.log" && [ -z "$(ls -A "$T/outside")" ]' "refuse a symlinked models root"
printf 'fetch-model-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
