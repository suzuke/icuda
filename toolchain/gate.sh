#!/bin/bash
# Offline gate. The optional argument is the recursive make executable (also used by the tests).
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root" || exit 1
make_cmd=${1:-make}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/icuda-gate.XXXXXX") || exit 1
trap 'rm -rf -- "$tmp"' EXIT
steps=(all test test-toolchain test-card-mock test-asan analyze)
failed=
trace_state=available
if [ -z "${ICUDA_TRACE:-}" ]; then trace_state=unset
elif [ ! -f "$ICUDA_TRACE.trace" ]; then trace_state=missing; fi
missing_128=0
missing_128_names=""
while IFS="$(printf '\t')" read -r path toolkit rest; do
  [ "$toolkit" = 12.8 ] || continue
  if [ ! -f "${NV_FIXTURES:-$root/test/fixtures-nvidia}/$path" ]; then
    missing_128=$((missing_128 + 1))
    missing_128_names="${missing_128_names}${missing_128_names:+, }$path"
  fi
done < "$root/toolchain/driver-fixtures.manifest"
summary() {
  local step lines
  echo 'gate: summary'
  for step in "${steps[@]}"; do
    if [ -f "$tmp/$step.status" ]; then
      lines=$(cat "$tmp/$step.counts")
      [ -n "$lines" ] || lines="no check count reported"
      printf 'gate: %s: %s; %s\n' "$step" "$(cat "$tmp/$step.status")" "$lines"
    else
      echo "gate: $step: not run"
    fi
  done
  [ "$trace_state" = available ] || echo "gate: boot-trace replay: not run (ICUDA_TRACE $trace_state)"
  [ -n "${ICUDA_NV_FIXTURES:-}" ] && [ -f "$ICUDA_NV_FIXTURES/cublaslt-cu128-deviceconstants.sm120.cubin" ] || echo 'gate: test_global: not run (ICUDA_NV_FIXTURES)'
  [ -n "${ICUDA_NV_FIXTURES:-}" ] && [ -f "$ICUDA_NV_FIXTURES/torch-cu128-unbounded-regs.sm120.cubin" ] || echo 'gate: test_thread_limit: not run (ICUDA_NV_FIXTURES)'
  if [ -z "${ICUDA_CUBIN_CORPUS:-}" ] || [ ! -d "$ICUDA_CUBIN_CORPUS" ] || ! find "$ICUDA_CUBIN_CORPUS" -type f \( -name '*.cubin' -o -name '*.elf' \) -print -quit | grep -q .; then
    echo 'gate: cubin corpus: not run (ICUDA_CUBIN_CORPUS)'
  fi
  [ -n "${ICUDA_NORM_CUBIN:-}" ] && [ -f "$ICUDA_NORM_CUBIN" ] || echo 'gate: reference image: not run (ICUDA_NORM_CUBIN)'
  [ "$missing_128" -eq 0 ] || echo "gate: 12.8 fixtures: $missing_128 missing ($missing_128_names)"
  if [ -n "$failed" ]; then echo "gate: FAILED at $failed"; return; fi
  local reasons=""
  if [ "$trace_state" = unset ]; then reasons='boot-trace replay not run — ICUDA_TRACE unset'
  elif [ "$trace_state" = missing ]; then reasons='boot-trace replay not run — ICUDA_TRACE has no <prefix>.trace'; fi
  if [ "$missing_128" -gt 0 ]; then
    reasons="${reasons}${reasons:+; }missing $missing_128 CUDA 12.8 fixtures"
  fi
  if [ -n "$reasons" ]; then echo "gate: PASS (reduced: $reasons)"
  else echo 'gate: PASS (full)'; fi
}
fail_input() { failed=$1; summary; exit 1; }
if [ -z "${ICUDA_FW_DIR:-}" ]; then
  ICUDA_FW_DIR=$root/build/firmware
  if ! bash toolchain/fetch-firmware.sh --verify --dest "$ICUDA_FW_DIR"; then
    printf 'gate: firmware missing or invalid; fetch with: bash toolchain/fetch-firmware.sh --dest %q\n' "$ICUDA_FW_DIR"
    fail_input firmware
  fi
elif [ ! -d "$ICUDA_FW_DIR" ]; then
  printf 'gate: firmware directory missing: %s; fetch with: bash toolchain/fetch-firmware.sh --dest %q\n' "$ICUDA_FW_DIR" "$root/build/firmware"
  fail_input firmware
fi
export ICUDA_FW_DIR
if [ "$trace_state" != available ]; then
  if [ "$trace_state" = missing ]; then echo "gate: no trace at $ICUDA_TRACE.trace"; fi
  unset ICUDA_TRACE
  case ${GATE_REQUIRE_TRACE:-} in ''|0) ;; *) echo 'gate: boot trace required (set ICUDA_TRACE)'; fail_input trace ;; esac
fi
# A command-line make assignment also lives in MAKEFLAGS; override it on every recursive make.
invoke_make() {
  if [ "$trace_state" = available ]; then "$make_cmd" --no-print-directory "$1"
  else "$make_cmd" --no-print-directory "$1" ICUDA_TRACE=; fi
}
run_step() {
  local step=$1 rc
  echo "gate: running $step"
  invoke_make "$step" 2>&1 | tee "$tmp/$step.log"
  rc=${PIPESTATUS[0]}
  # Keep the suites' own counts, never add unlike checks together. Driver runs are an aggregate.
  grep -E '^[[:alnum:]_-]+: ([0-9]+ checks run, [0-9]+ failed|[0-9]+ runs:|all [0-9]+ (checks|cases) passed|[0-9]+ checks, [0-9]+ failed)' "$tmp/$step.log" | paste -sd ';' - > "$tmp/$step.counts" || :
  if [ "$step" = analyze ]; then
    grep -E "^analyze: the driver's [0-9]+ files compile and report only the [0-9]+ known findings" "$tmp/$step.log" >> "$tmp/$step.counts" || :
  fi
  if [ "$rc" -eq 0 ]; then echo 'passed' > "$tmp/$step.status"; else echo "failed (exit $rc)" > "$tmp/$step.status"; fi
  return "$rc"
}
for step in all test test-card-mock test-asan analyze; do
  if ! run_step "$step"; then
    failed=$step
    if [ "$step" = test ] && grep -Eq "(^|[[:space:]/])g?make(\[[0-9]+\])?: \*\*\* \[([^]]*: )?test-toolchain\]" "$tmp/test.log"; then
      failed=test-toolchain
      echo "failed (included in test)" > "$tmp/test-toolchain.status"
      grep -E '^(setup-test|make-clean-test|verify-cubins-test|pins-test|fetch-firmware-test|fetch-llama-test|fetch-model-test|output-roots-test|gate-test): [0-9]+ checks run, [0-9]+ failed' "$tmp/test.log" | paste -sd ';' - > "$tmp/test-toolchain.counts" || :
    fi
    break
  fi
  if [ "$step" = test ]; then
    grep -E '^(setup-test|make-clean-test|verify-cubins-test|pins-test|fetch-firmware-test|fetch-llama-test|fetch-model-test|output-roots-test|gate-test): [0-9]+ checks run, [0-9]+ failed' "$tmp/test.log" | paste -sd ';' - > "$tmp/test-toolchain.counts" || :
    echo 'passed (included in test)' > "$tmp/test-toolchain.status"
  fi
done
summary
[ -z "$failed" ]
