#!/bin/bash
# Exercise the real readers in an isolated tree with verified local outputs.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd -P)
t=$(mktemp -d "${TMPDIR:-/tmp}/output-roots.XXXXXX") || exit 2
trap 'rm -rf -- "$t"' EXIT
mkdir -p "$t/repo/build/cuda" "$t/other" "$t/llama"
cp -R "$root/toolchain" "$t/repo/toolchain"
cp -R "${SHIM_CUBIN_DIR:-$root/build/cuda/shim-cubins}" "$t/repo/build/cuda/shim-cubins" || exit 2
cp -R "${DRIVER_FIXTURE_DIR:-$root/build/cuda/driver-fixtures}" "$t/repo/build/cuda/driver-fixtures" || exit 2
n=0 f=0
check() {
  local name=$1 key=$2; shift 2
  local out rc
  out=$(env -u SHIM_CUBIN_DIR -u DRIVER_FIXTURE_DIR ICUDA_OUT="$t/other" "$@" 2>&1); rc=$?
  n=$((n+1))
  if [ "$rc" -eq 0 ] && [[ $out == *"$key"* ]]; then echo "PASS $name";
  else echo "FAIL $name rc=$rc: $out"; f=$((f+1)); fi
}
check pipeline match bash "$t/repo/toolchain/pipeline.sh" --arch sm_86 --llama "$t/llama" cubins
check fixtures '' bash "$t/repo/toolchain/verify-driver-fixtures.sh" required
n=$((n+1))
if git -C "$root" check-ignore -q test/fixtures-nvidia/fuzz-seeds/relaempty-sm90.bin; then echo 'PASS ignore_optional_tree'
else echo 'FAIL ignore_optional_tree'; f=$((f+1)); fi
mkdir -p "$t/fake/drv" "$t/empty"
printf '#!/bin/bash\nexit 0\n' > "$t/fake/stub"
chmod +x "$t/fake/stub"
for name in $(sed -nE 's/.*(run|run_optional) (test_[a-z_]+) .*/\2/p' "$root/libicuda/test/drv/run.sh" | sort -u); do
  ln -s "$t/fake/stub" "$t/fake/drv/$name"
done
out=$(cd "$root" && NV_FIXTURES="$t/empty" DRIVER_FIXTURE_DIR="$t/repo/build/cuda/driver-fixtures" bash libicuda/test/drv/run.sh "$t/fake" 2>&1); rc=$?
n=$((n+1))
if [ "$rc" -eq 0 ] && [[ $out == *'SKIP test_cubin_malformed accept:'* ]]; then echo 'PASS accept_corpus_skip'
else echo 'FAIL accept_corpus_skip'; f=$((f+1)); fi
echo "output-roots-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
