#!/bin/bash
set -u
root=$(cd "$(dirname "$0")/../.." && pwd -P)
t=$(mktemp -d "${TMPDIR:-/tmp}/setup-test.XXXXXX") || exit 2
trap 'rm -rf -- "$t"' EXIT
mkdir -p "$t/repo" "$t/bin"
cp -R "$root/toolchain" "$root/shim" "$root/libicuda" "$t/repo/"
cp -R "${SHIM_CUBIN_DIR:-$root/build/cuda/shim-cubins}" "$t/cubins" || exit 2
cp -R "${DRIVER_FIXTURE_DIR:-$root/build/cuda/driver-fixtures}" "$t/fixtures" || exit 2
cat > "$t/bin/docker" <<'STUB'
#!/bin/bash
if [ "$1" = image ]; then sed -n 's/^ICUDA_CUDA_IMAGE_ID=//p' "$TEST_REPO/toolchain/pins.env"; exit; fi
printf 'run\n' >> "$TEST_LOG"
[ "${TEST_FAIL:-0}" != 1 ] || { echo 'fake docker failure'; exit 1; }
out= dest= last=
while [ "$#" -gt 0 ]; do
  if [ "$1" = -v ]; then case "$2" in *:/o) out=${2%:/o};; *:/dest) dest=${2%:/dest};; esac; shift; fi
  if [ "$last" = -o ]; then name=${1##*/}; fi
  last=$1; shift
done
if [ -n "$dest" ]; then
  mkdir -p "$dest/include/crt" "$dest/include/cccl"
  touch "$dest/include/cublas_v2.h"
  printf '13.0.3\n' > "$dest/.cuda-version"
elif [ -n "${name:-}" ]; then
  file=$(find "$TEST_CUBINS" -name "$name" -type f | head -1)
  cp "$file" "$out/$name"
else
  cp -R "$TEST_FIXTURES"/. "$out"/
  echo fake > "$out/nvcc-version.txt"
fi
STUB
chmod +x "$t/bin/docker"
export PATH="$t/bin:$PATH" CONTAINER_RUNTIME=docker TEST_REPO="$t/repo" TEST_LOG="$t/log" TEST_CUBINS="$t/cubins" TEST_FIXTURES="$t/fixtures" ICUDA_OUT="$t/repo/build/cuda" SHIM_CUBIN_DIR="$t/repo/build/cuda/shim-cubins" DRIVER_FIXTURE_DIR="$t/repo/build/cuda/driver-fixtures"
n=0 f=0
check() { n=$((n+1)); if eval "$1"; then echo "PASS $2"; else echo "FAIL $2"; f=$((f+1)); fi; }
run() { bash "$t/repo/toolchain/setup.sh" "$@" > "$t/output" 2>&1; }
run --dry-run; rc=$?
check '[ "$rc" = 0 ] && grep -q fetch-cuda-headers "$t/output" && grep -q build-cubins "$t/output" && ! grep -q build-driver-fixtures "$t/output" && [ ! -e "$TEST_LOG" ]' dry_run_default
run --dry-run --with-tests; rc=$?
check '[ "$rc" = 0 ] && [ "$(grep -E "^\\+ bash .*toolchain/(fetch-cuda-headers|build-cubins|build-driver-fixtures)" "$t/output" | sed -E "s@.*/(.*)\\.sh.*@\\1@" | tr "\\n" " ")" = "fetch-cuda-headers build-cubins build-driver-fixtures " ] && [ ! -e "$TEST_LOG" ]' dry_run_order
run --bogus; rc=$?
check '[ "$rc" != 0 ]' reject_unknown
TEST_FAIL=1 run --with-tests; rc=$?
check '[ "$rc" != 0 ] && grep -q "fake docker failure" "$t/output" && [ "$(wc -l < "$TEST_LOG" | tr -d " ")" = 1 ]' stop_on_failure
: > "$TEST_LOG"
run --with-tests; rc=$?
check '[ "$rc" = 0 ] && [ "$(wc -l < "$TEST_LOG" | tr -d " ")" = 10 ]' build_all
: > "$TEST_LOG"
run --with-tests; rc=$?
check '[ "$rc" = 0 ] && [ ! -s "$TEST_LOG" ] && [ "$(grep -c "have .*verified" "$t/output")" = 3 ]' skip_verified
printf bad >> "$SHIM_CUBIN_DIR/shim/kernels/copy1d.sm_86.cubin"
run --with-tests; rc=$?
check '[ "$rc" = 0 ] && [ -s "$TEST_LOG" ] && grep -q "build-cubins" "$t/output"' tamper_rebuild
: > "$TEST_LOG"
run --force --with-tests; rc=$?
check '[ "$rc" = 0 ] && [ "$(wc -l < "$TEST_LOG" | tr -d " ")" = 10 ]' force_rebuild
printf 'setup-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
