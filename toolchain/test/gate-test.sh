#!/bin/bash
# Exercise a copy of gate.sh with a fake recursive make and firmware verifier; no real suites or network.
set -u
src=${1:-toolchain/gate.sh}
t=$(mktemp -d "${TMPDIR:-/tmp}/gate-test.XXXXXX") || exit 2
trap 'rm -rf -- "$t"' EXIT
mkdir -p "$t/repo/toolchain" "$t/fw" "$t/repo/build"
cp "$src" "$t/repo/toolchain/gate.sh"
cat > "$t/repo/toolchain/fetch-firmware.sh" <<'STUB'
#!/bin/bash
exit 1
STUB
cat > "$t/make" <<'STUB'
#!/bin/bash
step=${*: -1}
echo "$step" >> "$GATE_TEST_CALLS"
echo "$step: 3 checks run, 0 failed"
[ "$step" != "${GATE_TEST_FAIL:-}" ]
STUB
chmod +x "$t/make"
export GATE_TEST_CALLS=$t/calls
n=0 f=0
check() {
  local name=$1 expected=$2 needle=$3; shift 3
  : > "$GATE_TEST_CALLS"
  local out rc
  out=$(env -u ICUDA_FW_DIR -u ICUDA_TRACE -u GATE_REQUIRE_TRACE -u ICUDA_NV_FIXTURES -u ICUDA_CUBIN_CORPUS -u ICUDA_NORM_CUBIN -u GATE_TEST_FAIL "$@" bash "$t/repo/toolchain/gate.sh" "$t/make" 2>&1); rc=$?
  n=$((n + 1))
  if { { [ "$expected" = pass ] && [ "$rc" -eq 0 ]; } || { [ "$expected" = fail ] && [ "$rc" -ne 0 ]; }; } && [[ $out == *"$needle"* ]]; then
    echo "PASS  $name"
  else
    f=$((f + 1)); echo "FAIL  $name (rc $rc; expected $expected, '$needle')"; printf '%s\n' "$out" | tail -5
  fi
}
check firmware_missing fail 'bash toolchain/fetch-firmware.sh --dest' ICUDA_FW_DIR="$t/missing"
check firmware_default_missing fail 'bash toolchain/fetch-firmware.sh --dest'
check trace_unset pass 'gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE unset)' ICUDA_FW_DIR="$t/fw"
check trace_missing pass 'gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE unset)' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/missing"
check trace_required fail 'gate: FAILED at trace' ICUDA_FW_DIR="$t/fw" GATE_REQUIRE_TRACE=1
check failing_step fail 'gate: FAILED at test-card-mock' ICUDA_FW_DIR="$t/fw" GATE_TEST_FAIL=test-card-mock
n=$((n + 1))
if [ "$(cat "$GATE_TEST_CALLS")" = "$(printf 'all\ntest\ntest-card-mock')" ]; then echo 'PASS  stops_after_failure'; else f=$((f + 1)); echo 'FAIL  stops_after_failure'; cat "$GATE_TEST_CALLS"; fi
: > "$t/boot.trace"
check full pass 'gate: PASS (full)' ICUDA_FW_DIR="$t/fw" ICUDA_TRACE="$t/boot"
check optional_inputs pass 'gate: cubin corpus: not run (ICUDA_CUBIN_CORPUS)' ICUDA_FW_DIR="$t/fw"
echo "gate-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
