#!/bin/bash
# Offline stage-3 evidence checks: out-of-order log delivery and exact preflight reasons.
set -u
HERE=$(cd "$(dirname "$0")/../.." && pwd)
E="$HERE/test/card/stage3-evidence.sh"
D=$(mktemp -d /tmp/icuda-stage3-evidence.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if ! eval "$1"; then fails=$((fails + 1)); echo "FAIL: $2"; fi; }
cat > "$D/stream" <<'LOG'
2026-11-22 10:00:02.123 kernel[0]: DART exception (late delivery)
2026-11-22 10:00:05.123 kernel[0]: InvalidPTE (after mark)
2026-11-22 10:00:01.123 other[1]: DART exception (not kernel)
LOG
split=$(bash "$E" split "$D/stream" '2026-11-22 10:00:04' 2>/dev/null); rc=$?
check '[ "$rc" = 0 ] && [ "$split" = "1 1 0" ]' "classify by event time, not delivery order ($rc: $split)"
printf '%s\n' 'bad timestamp kernel[0]: DART exception' >> "$D/stream"
split=$(bash "$E" split "$D/stream" '2026-11-22 10:00:04' 2>/dev/null); rc=$?
check '[ "$rc" != 0 ] && [ "$split" = "1 1 1" ]' "unknown fault timestamps fail closed ($rc: $split)"
printf '%s\n' 'VERDICT: ABORT - do not touch the GPU [new DART error data]' > "$D/preflight"
bash "$E" preflight "$D/preflight" >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "a pre-kill DART fault never excuses a preflight abort"
printf '%s\n' 'VERDICT: OK to proceed (one GPU step at a time)' > "$D/preflight"
bash "$E" preflight "$D/preflight" >/dev/null; rc=$?
check '[ "$rc" = 0 ]' "a clean preflight is accepted"
printf '%s\n' 'VERDICT: OK to proceed' 'VERDICT: ABORT - later safety check failed' > "$D/preflight"
bash "$E" preflight "$D/preflight" >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "an earlier OK cannot override the final abort"
printf '%s\n' 'VERDICT: ABORT - do not touch the GPU [new DART error data; another failure]' > "$D/preflight"
bash "$E" preflight "$D/preflight" >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "a second preflight failure is never forgiven"
mark=$(TZ=UTC bash "$E" kill-mark 1000000499); rc=$?
check '[ "$rc" = 0 ] && [ "$mark" = "1970-01-12 13:46:40" ]' "mark starts at the second containing the kill, not the following second"
printf '%s\n' '1970-01-12 13:46:40.500 kernel[0]: DART exception after the kill' > "$D/boundary"
split=$(bash "$E" split "$D/boundary" "$mark" 2>/dev/null); rc=$?
check '[ "$rc" = 0 ] && [ "$split" = "0 1 0" ]' "a fault in the kill's second is never forgiven ($rc: $split)"
bash "$E" latency 1000 6000 >/dev/null; rc=$?
check '[ "$rc" = 0 ]' "five-second upper bound is accepted"
bash "$E" latency 1000 6001 >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "more than five seconds is refused"
bash "$E" latency 1000 999 >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "a reversed monotonic interval is refused"
bash "$E" latency invalid 1000 >/dev/null; rc=$?
check '[ "$rc" != 0 ]' "a missing or malformed timestamp is refused"
printf 'stage3-evidence-test: %s checks run, %s failed\n' "$checks" "$fails"
[ "$checks" -gt 0 ] && [ "$fails" = 0 ]
