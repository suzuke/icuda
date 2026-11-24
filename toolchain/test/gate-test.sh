#!/bin/bash
# Exercise a copy of gate.sh with a fake recursive make and firmware verifier; no real suites or network.
set -u
src=${1:-toolchain/gate.sh}
t=$(mktemp -d "${TMPDIR:-/tmp}/gate-test.XXXXXX") || exit 2
t=$(cd "$t" && pwd -P)
trap 'rm -rf -- "$t"' EXIT
mkdir -p "$t/repo/toolchain" "$t/fw" "$t/repo/build"
cp "$src" "$t/repo/toolchain/gate.sh"
cp toolchain/driver-fixtures.manifest "$t/repo/toolchain/driver-fixtures.manifest"
cat > "$t/repo/toolchain/fetch-firmware.sh" <<'STUB'
#!/bin/bash
printf '<%s>' "$@" > "$GATE_TEST_VERIFY_LOG"
exit "${GATE_TEST_VERIFY_RC:-1}"
STUB
cat > "$t/make" <<'STUB'
#!/bin/bash
step=
for arg in "$@"; do
  case $arg in all|test|test-card-mock|test-asan|analyze) step=$arg ;; esac
done
echo "$step" >> "$GATE_TEST_CALLS"
printf '%s\n' "${ICUDA_FW_DIR:-}" >> "$GATE_TEST_FW_SEEN"
if [ "$step" = test ]; then
  case ${GATE_TEST_TOOLCHAIN:-} in
    gnu3) echo 'output-roots-test: 7 checks run, 1 failed'; echo 'make[2]: *** [test-toolchain] Error 1'; exit 2 ;;
    gnu4) echo 'gmake[2]: *** [Makefile:7: test-toolchain] Error 1'; exit 2 ;;
  esac
fi
if [ "$step" = test ]; then
  for suite in output-roots-test fetch-llama-test fetch-model-test; do echo "$suite: 3 checks run, 0 failed"; done
fi
echo "$step: 3 checks run, 0 failed"
[ "$step" != "${GATE_TEST_FAIL:-}" ]
STUB
chmod +x "$t/make"
export GATE_TEST_CALLS=$t/calls GATE_TEST_FW_SEEN=$t/fw-seen GATE_TEST_VERIFY_LOG=$t/verify-log
n=0 f=0
check() {
  local name=$1 expected=$2 needle=$3; shift 3
  : > "$GATE_TEST_CALLS"
  local out rc
  out=$(env -u NV_FIXTURES -u ICUDA_FW_DIR -u ICUDA_TRACE -u GATE_REQUIRE_TRACE -u ICUDA_NV_FIXTURES -u ICUDA_CUBIN_CORPUS -u ICUDA_NORM_CUBIN -u GATE_TEST_FAIL -u GATE_TEST_TOOLCHAIN -u GATE_TEST_VERIFY_RC "$@" bash "$t/repo/toolchain/gate.sh" "$t/make" 2>&1); rc=$?
  n=$((n + 1))
  if { { [ "$expected" = pass ] && [ "$rc" -eq 0 ]; } || { [ "$expected" = fail ] && [ "$rc" -ne 0 ]; }; } && [[ $out == *"$needle"* ]]; then
    echo "PASS  $name"
  else
    f=$((f + 1)); echo "FAIL  $name (rc $rc; expected $expected, '$needle')"; printf '%s\n' "$out" | tail -5
  fi
}
check firmware_missing fail 'bash toolchain/fetch-firmware.sh --dest' ICUDA_FW_DIR="$t/missing"
check firmware_default_missing fail 'bash toolchain/fetch-firmware.sh --dest'
check trace_unset pass 'gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE unset; missing 5 CUDA 12.8 fixtures)' ICUDA_FW_DIR="$t/fw"
check trace_missing pass 'gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE has no <prefix>.trace; missing 5 CUDA 12.8 fixtures)' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/missing"
check trace_required fail 'gate: FAILED at trace' ICUDA_FW_DIR="$t/fw" GATE_REQUIRE_TRACE=1
check trace_required_nonzero fail 'gate: FAILED at trace' ICUDA_FW_DIR="$t/fw" GATE_REQUIRE_TRACE=yes
check trace_required_zero pass 'gate: PASS (reduced:' ICUDA_FW_DIR="$t/fw" GATE_REQUIRE_TRACE=0
check toolchain_gnu3 fail 'gate: FAILED at test-toolchain' ICUDA_FW_DIR="$t/fw" GATE_TEST_TOOLCHAIN=gnu3
check toolchain_failed_counts fail 'gate: test-toolchain: failed (included in test); output-roots-test: 7 checks run, 1 failed' ICUDA_FW_DIR="$t/fw" GATE_TEST_TOOLCHAIN=gnu3
check toolchain_gnu4 fail 'gate: FAILED at test-toolchain' ICUDA_FW_DIR="$t/fw" GATE_TEST_TOOLCHAIN=gnu4
check failing_step fail 'gate: FAILED at test-card-mock' ICUDA_FW_DIR="$t/fw" GATE_TEST_FAIL=test-card-mock
n=$((n + 1))
if [ "$(cat "$GATE_TEST_CALLS")" = "$(printf 'all\ntest\ntest-card-mock')" ]; then echo 'PASS  stops_after_failure'; else f=$((f + 1)); echo 'FAIL  stops_after_failure'; cat "$GATE_TEST_CALLS"; fi
: > "$t/boot.trace"
mkdir -p "$t/nv/spike" "$t/nv/fuzz-seeds"
while IFS="$(printf '\t')" read -r path toolkit rest; do
  [ "$toolkit" = 12.8 ] || continue
  mkdir -p "$t/nv/$(dirname "$path")"
  : > "$t/nv/$path"
done < "$t/repo/toolchain/driver-fixtures.manifest"
check full pass 'gate: PASS (full)' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/boot" NV_FIXTURES="$t/nv"
check summary_roots pass 'gate: test-toolchain: passed (included in test); output-roots-test: 3 checks run, 0 failed;fetch-llama-test: 3 checks run, 0 failed;fetch-model-test: 3 checks run, 0 failed' ICUDA_FW_DIR="$t/fw"
check missing_128 pass 'gate: 12.8 fixtures: 5 missing' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/boot" NV_FIXTURES="$t/absent"
check missing_128_name pass 'abi7-sm80.cubin' ICUDA_FW_DIR="$t/fw" NV_FIXTURES="$t/absent"
check reduced_128 pass 'gate: PASS (reduced: missing 5 CUDA 12.8 fixtures)' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/boot" NV_FIXTURES="$t/absent"
check optional_inputs pass 'gate: cubin corpus: not run (ICUDA_CUBIN_CORPUS)' ICUDA_FW_DIR="$t/fw"

# Default firmware: verify exactly, and every stubbed step must inherit the selected path.
: > "$GATE_TEST_FW_SEEN"; : > "$GATE_TEST_VERIFY_LOG"
out=$(env -u NV_FIXTURES -u ICUDA_FW_DIR -u ICUDA_TRACE -u GATE_REQUIRE_TRACE -u GATE_TEST_FAIL -u GATE_TEST_TOOLCHAIN \
  GATE_TEST_VERIFY_RC=0 bash "$t/repo/toolchain/gate.sh" "$t/make" 2>&1); rc=$?
n=$((n + 1))
if [ "$rc" -eq 0 ] && [ "$(cat "$GATE_TEST_VERIFY_LOG")" = "<--verify><--dest><$t/repo/build/firmware>" ] &&
   [ "$(wc -l < "$GATE_TEST_FW_SEEN" | tr -d ' ')" = 5 ] &&
   [ "$(sort -u "$GATE_TEST_FW_SEEN")" = "$t/repo/build/firmware" ]; then
  echo 'PASS  firmware_verified_exported'
else
  f=$((f + 1)); echo "FAIL  firmware_verified_exported (rc $rc, verifier: $(cat "$GATE_TEST_VERIFY_LOG"), step firmware: $(sort -u "$GATE_TEST_FW_SEEN"))"
fi
# A real parent and child make exercise MAKEFLAGS propagation of a command-line variable.
cat > "$t/parent.mk" <<'MAKEFILE'
.PHONY: gate
gate:
	+@bash "$(GATE_TEST_SCRIPT)" "$(GATE_TEST_CHILD)"
MAKEFILE
cat > "$t/child.mk" <<'MAKEFILE'
.PHONY: all test test-card-mock test-asan analyze
all test test-card-mock test-asan analyze:
	@test -z "$$ICUDA_TRACE" || { echo "trace leaked: $$ICUDA_TRACE"; exit 1; }
	@echo "$@: 1 checks run, 0 failed"
MAKEFILE
cat > "$t/child-make" <<'STUB'
#!/bin/bash
exec make --no-print-directory -f "$GATE_TEST_CHILD_MK" "$@"
STUB
chmod +x "$t/child-make"
out=$(env -u NV_FIXTURES -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u ICUDA_TRACE -u GATE_REQUIRE_TRACE \
  ICUDA_FW_DIR="$t/fw" GATE_TEST_SCRIPT="$t/repo/toolchain/gate.sh" GATE_TEST_CHILD="$t/child-make" \
  GATE_TEST_CHILD_MK="$t/child.mk" nice -n 19 make -j2 --no-print-directory -f "$t/parent.mk" gate ICUDA_TRACE="$t/missing" 2>&1); rc=$?
n=$((n + 1))
if [ "$rc" -eq 0 ] && [[ $out == *'gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE has no <prefix>.trace; missing 5 CUDA 12.8 fixtures)'* ]]; then
  echo 'PASS  make_variable_missing_trace'
else
  f=$((f + 1)); echo "FAIL  make_variable_missing_trace (rc $rc)"; printf '%s\n' "$out" | tail -7
fi
echo "gate-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
