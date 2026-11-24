#!/bin/bash
# Exercise the real readers in an isolated tree with verified local outputs.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd -P)
t=$(mktemp -d "${TMPDIR:-/tmp}/output-roots.XXXXXX") || exit 2
t=$(cd "$t" && pwd -P)
trap 'rm -rf -- "$t"' EXIT
mkdir -p "$t/repo/build/cuda" "$t/other" "$t/llama"
mkdir -p "$t/repo/shim" "$t/repo/libicuda/test/drv" "$t/repo/test/card" "$t/bin"
cp "$root/Makefile" "$t/repo/Makefile"
cp "$root/shim/shim.mk" "$t/repo/shim/shim.mk"
cp -R "$root/libicuda/test/drv/fixtures" "$t/repo/libicuda/test/drv/fixtures"
cp "$root/libicuda/test/drv/run.sh" "$t/repo/libicuda/test/drv/run.sh"
cp "$root/test/card/kill-client-test.sh" "$t/repo/test/card/kill-client-test.sh"
cp -R "$root/toolchain" "$t/repo/toolchain"
cp -R "${SHIM_CUBIN_DIR:-$root/build/cuda/shim-cubins}" "$t/repo/build/cuda/shim-cubins" || exit 2
cp -R "${DRIVER_FIXTURE_DIR:-$root/build/cuda/driver-fixtures}" "$t/repo/build/cuda/driver-fixtures" || exit 2
n=0 f=0
check() {
  local name=$1 key=$2; shift 2
  local out rc
  out=$(env -u SHIM_CUBIN_DIR -u DRIVER_FIXTURE_DIR -u MAKEFLAGS -u MFLAGS -u MAKEOVERRIDES ICUDA_OUT="$t/other" "$@" 2>&1); rc=$?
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
# Exercise the actual make recipes with fixed defaults and a different pipeline output.
check make_shim 'cubins match' bash -c 'cd "$1" && make -j2 verify-shim-cubins' _ "$t/repo"
check make_fixtures '' bash -c 'cd "$1" && make -j2 verify-driver-fixtures' _ "$t/repo"
printf '#!/bin/sh\nexit 99\n' > "$t/bin/docker"
chmod +x "$t/bin/docker"
check cubins_install_default "$t/repo/build/cuda/shim-cubins/shim/kernels/" env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker bash "$t/repo/toolchain/build-cubins.sh" --install --dry-run
check cubins_install_override "$t/custom/shim/kernels/" env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker SHIM_CUBIN_DIR="$t/custom" bash "$t/repo/toolchain/build-cubins.sh" --install --dry-run
check fixtures_install_default "$t/repo/build/cuda/driver-fixtures" env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker bash "$t/repo/toolchain/build-driver-fixtures.sh" --dry-run
check fixtures_install_override "$t/custom-fixtures" env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker DRIVER_FIXTURE_DIR="$t/custom-fixtures" bash "$t/repo/toolchain/build-driver-fixtures.sh" --dry-run
# Fake Docker publishes known verified fixtures to the container output mount.
cat > "$t/bin/docker" <<'STUB'
#!/bin/bash
if [ "$1" = image ]; then sed -n 's/^ICUDA_CUDA_IMAGE_ID=//p' "$TEST_PINS"; exit; fi
while [ "$#" -gt 0 ]; do
  if [ "$1" = -v ]; then
    case "$2" in *:/o) out=${2%:/o};; esac
    shift
  fi
  shift
done
cp -R "$TEST_FIXTURES"/. "$out"/
printf 'fake nvcc\n' > "$out/nvcc-version.txt"
STUB
chmod +x "$t/bin/docker"
out=$(env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker TEST_PINS="$t/repo/toolchain/pins.env" TEST_FIXTURES="$t/repo/build/cuda/driver-fixtures" ICUDA_OUT="$t/other" DRIVER_FIXTURE_DIR="$t/published" bash "$t/repo/toolchain/build-driver-fixtures.sh" 2>&1); rc=$?
n=$((n+1))
if [ "$rc" -eq 0 ] && [ -f "$t/published/nvcc-version.txt" ] && DRIVER_FIXTURE_DIR="$t/published" bash "$t/repo/toolchain/verify-driver-fixtures.sh" required >/dev/null 2>&1; then echo 'PASS fixtures_publish_override'
else echo "FAIL fixtures_publish_override rc=$rc: $out"; f=$((f+1)); fi
for args in '--candidate --candidate' '--dry-run --dry-run' "''"; do
  eval "set -- $args"
  out=$(env PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker bash "$t/repo/toolchain/build-driver-fixtures.sh" "$@" 2>&1); rc=$?
  n=$((n+1))
  if [ "$rc" -ne 0 ] && [[ $out == *usage:* ]]; then echo "PASS fixtures_reject_$args"; else echo "FAIL fixtures_reject_$args rc=$rc"; f=$((f+1)); fi
done
# The driver stub prints its arguments, exposing the path passed to a real test invocation.
printf '#!/bin/bash\nprintf "%%s\\n" "$*"\n' > "$t/fake/stub"
check driver_default 'build/cuda/driver-fixtures/spike/vecadd.sm120.cubin' bash -c 'cd "$1" && NV_FIXTURES="$2" bash libicuda/test/drv/run.sh "$3"' _ "$t/repo" "$t/empty" "$t/fake"
# Stop the card test at its first verifier; capture its actual --root argument.
cat > "$t/repo/toolchain/verify-cubins.sh" <<'STUB'
#!/bin/bash
printf '%s\n' "$*" > "$ROOT_PROBE"
exit 1
STUB
out=$(env -u SHIM_CUBIN_DIR ICUDA_OUT="$t/other" ROOT_PROBE="$t/card-root" bash "$t/repo/test/card/kill-client-test.sh" "$t/fake" 2>&1); rc=$?
n=$((n+1))
if [ "$rc" -eq 1 ] && [ "$(cat "$t/card-root" 2>/dev/null)" = "--root $t/repo/build/cuda/shim-cubins" ]; then echo 'PASS card_default'
else echo "FAIL card_default rc=$rc root=$(cat "$t/card-root" 2>/dev/null) $out"; f=$((f+1)); fi
echo "output-roots-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
