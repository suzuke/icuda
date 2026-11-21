#!/bin/bash
# make test-record (and part of make test / test-asan): the boot recorder end to end on the fake-card path, no card.
# mock_tg stands in for the TinyGPU server at a socket in a fresh directory (never ${TMPDIR}tinygpu.sock), icudad
# serves it as it serves the card, and:
#   1 drv/test_record: the recorder's own round trip (record -> replay -> 0 divergences, the must-diverge cases, the
#     bounds, the atomic finish, ICUDA_RECORD on and off); it also seeds the mock with a GA106's identity
#   2 bootrec under ICUDA_RECORD, exactly as the card run starts it (the environment scrubbed, TINYNV_SOCKET at icudad):
#     the cold open through the driver's public API, recorded. The mock has no firmware behind it and this tree no
#     firmware images, so the boot stops at the firmware, and the exit teardown runs and is recorded after it
#   3 bootrec --check on that trace, then test_dev on it (the same binary as the card trace's replay, with
#     TINYNV_ALLOW_NO_FIRMWARE=1): all checks pass; and on a copy with one recorded write changed, test_dev must fail
#   usage: test/record-roundtrip.sh BUILD_DIR       Prints "N checks run, F failed"; fails unless F is 0 and N is not.
set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
D=$(mktemp -d /tmp/icuda-record.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
PIDS=()
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"}; do kill -TERM "$p" 2>/dev/null; wait "$p" 2>/dev/null; done; }
trap cleanup EXIT
for x in mock_tg icudad bootrec drv/test_record drv/test_dev; do [ -x "$B/$x" ] || { echo "record-roundtrip: $B/$x missing"; exit 1; }; done
echo "record-roundtrip: working in $D"
# nothing of the caller's driver knobs reaches any process here
for v in $(env | grep -Eo '^(TINYNV_|ICUDA_|ICUDAD_)[A-Za-z0-9_]*=' | tr -d =); do unset "$v"; done
"$B/mock_tg" --listen "$D/mock.sock" 2>"$D/mock.log" &
PIDS+=($!)
for _ in $(seq 1 300); do [ -S "$D/mock.sock" ] && break; sleep 0.01; done
"$B/icudad" --listen "$D/icudad.sock" --upstream "$D/mock.sock" 2>"$D/icudad.log" &
PIDS+=($!)
for _ in $(seq 1 300); do [ -S "$D/icudad.sock" ] && break; sleep 0.01; done
check '[ -S "$D/icudad.sock" ]' "icudad listens (log: $D/icudad.log)"
bounded() { perl -e 'alarm shift; exec @ARGV or exit 127' "$@"; }

echo "1: the recorder's round trip (drv/test_record)"
bounded 120 "$B/drv/test_record" "$D/icudad.sock" "$D" > "$D/test_record.out" 2>&1; rc=$?
tail -3 "$D/test_record.out" | sed 's/^/  /'
check '[ $rc = 0 ] && grep -q "record round trip: all [0-9]* checks passed" "$D/test_record.out"' "test_record passed (rc $rc; $D/test_record.out)"
grep "FAIL" "$D/test_record.out" | head -10 | sed 's/^/  /'

echo "2: bootrec under ICUDA_RECORD through icudad, as the card run starts it"
bounded 120 env TINYNV_SOCKET="$D/icudad.sock" ICUDA_RECORD="$D/boot" "$B/bootrec" > "$D/bootrec.out" 2> "$D/bootrec.err"; rc=$?
grep -E "record:|bootrec:" "$D/bootrec.err" | head -6 | sed 's/^/  /'
check 'grep -q "^\[bootrec\] libicuda build icuda " "$D/bootrec.err" && grep -q "record: finished: $D/boot.trace" "$D/bootrec.err"' \
  "bootrec named its build and the recorder finished at exit"
check '[ $rc = 1 ] && grep -q "bootrec: boot failed" "$D/bootrec.err"' "the boot stopped where this tree has no firmware (rc $rc)"
check '[ -f "$D/boot.trace" ] && [ -f "$D/boot.blob" ] && [ ! -e "$D/boot.trace.part" ] && grep -q "^# icuda-record: live" "$D/boot.trace" && ! grep -q "submission: recorded" "$D/boot.trace"' \
  "a complete trace, marked live, not claiming work submission"

echo "3: the trace checked and replayed by test_dev"
"$B/bootrec" --check "$D/boot" > "$D/check.out" 2>&1; rc=$?
check '[ $rc = 0 ] && grep -q "complete, parses, every read matches its blob" "$D/check.out"' "bootrec --check (rc $rc; $D/check.out)"
bounded 120 env TINYNV_SOCKET= TINYNV_ALLOW_NO_FIRMWARE=1 "$B/drv/test_dev" "$D/boot" > "$D/test_dev.out" 2>&1; rc=$?
grep -E "^replay|^a libicuda|first divergence|FAIL|checks" "$D/test_dev.out" | head -8 | sed 's/^/  /'
check '[ $rc = 0 ] && grep -q "^all checks passed" "$D/test_dev.out" && grep -q "^a libicuda recording" "$D/test_dev.out" && grep -qE "^replay \(fast\): [0-9]+ of [0-9]+ recorded operations reproduced, 0 tolerated, 0 divergences" "$D/test_dev.out"' \
  "test_dev replays the recorded open with 0 divergences (rc $rc; $D/test_dev.out)"
# must fail: one recorded register write of the open changed by one hash digit
n=$(grep -n '^mmiow ' "$D/boot.trace" | head -1 | cut -d: -f1)
awk -v n="$n" 'NR == n { h = $5; d = substr(h, length(h)); $5 = substr(h, 1, length(h) - 1) (d == "0" ? "1" : "0") } { print }' "$D/boot.trace" > "$D/bad.trace"
cp "$D/boot.blob" "$D/bad.blob"
bounded 120 env TINYNV_SOCKET= TINYNV_ALLOW_NO_FIRMWARE=1 "$B/drv/test_dev" "$D/bad" > "$D/test_dev-bad.out" 2>&1; rc=$?
check '[ -n "$n" ] && [ $rc != 0 ] && grep -q "first divergence: line $n:" "$D/test_dev-bad.out"' "test_dev refuses a trace with write line $n altered (rc $rc; $D/test_dev-bad.out)"
# ICUDA_TRACE_SHA pins a libicuda recording when it is given
bounded 120 env TINYNV_SOCKET= TINYNV_ALLOW_NO_FIRMWARE=1 ICUDA_TRACE_SHA=0000 "$B/drv/test_dev" "$D/boot" > "$D/test_dev-pin.out" 2>&1; rc=$?
check '[ $rc != 0 ] && grep -q "not the one ICUDA_TRACE_SHA names" "$D/test_dev-pin.out"' "a wrong ICUDA_TRACE_SHA fails (rc $rc)"

echo "record-roundtrip: $checks checks run, $fails failed (logs in $D)"
[ "$fails" = 0 ] && [ "$checks" -gt 0 ] && rm -rf "$D"
[ "$fails" = 0 ] && [ "$checks" -gt 0 ]
