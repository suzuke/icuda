#!/bin/bash
# make test-bmclear: icuda-bmclear (icudad/bmclear.c), the one-shot bus-master clear, against mock_tg. Every case runs
# its own mock in a fresh /tmp directory; the real-socket case uses a fake TMPDIR whose tinygpu.sock is a mock, so the
# real server's socket is never named. Nothing here starts, signals or connects to TinyGPU.app; the only processes it
# kills are the mocks and holders it started, by pid.
#   usage: test/bmclear-test.sh BUILD_DIR
# Prints "N checks run, F failed"; fails unless F is 0 and N is not.
set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
HERE=$(cd "$(dirname "$0")/.." && pwd)
CLR=$B/icuda-bmclear
D=$(mktemp -d /tmp/icuda-bmclear.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
PIDS=()
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"}; do kill -KILL "$p" 2>/dev/null; wait "$p" 2>/dev/null; done; }
trap cleanup EXIT
echo "test-bmclear: working in $D"
for x in mock_tg icuda-bmclear; do [ -x "$B/$x" ] || { echo "test-bmclear: $B/$x missing"; exit 1; }; done
TG_BEFORE=$(pgrep -f '^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server' | tr '\n' ' ')

# start_mock NAME [ENV=VAL ...]: a tracing mock at $D/NAME.sock
start_mock() {
  local name=$1; shift
  env MOCK_TG_TRACE=1 "$@" "$B/mock_tg" --listen "$D/$name.sock" 2>"$D/$name.mock.log" &
  MPID=$!
  PIDS+=($MPID)
  for _ in $(seq 1 300); do [ -S "$D/$name.sock" ] && break; sleep 0.01; done
}
# a client that connects and is served, holding the session without sending anything (the mock waits in recv)
hold() {
  perl -MIO::Socket::UNIX -e 'my $s = IO::Socket::UNIX->new(Peer => $ARGV[0]) or die "hold: $!\n"; sleep 600' "$1" 2>/dev/null &
  HPID=$!; PIDS+=($HPID); sleep 0.2
}
has() { grep -q -- "$2" "$1" 2>/dev/null; }
last_cmd() { sed -n 's/.*mock: PCI_COMMAND=\(0x[0-9a-f]*\).*/\1/p' "$1" | tail -1; }
run() {   # run NAME ARGS...: the clear, its exit status in RC, its stderr in $D/NAME.err, its time in MS
  local name=$1; shift
  local t0; t0=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
  "$CLR" "$@" 2>"$D/$name.err"
  RC=$?
  MS=$(( $(perl -MTime::HiRes=time -e 'printf "%d", time * 1000') - t0 ))
}

echo "1: normal: bus mastering on, cleared and read back"
start_mock normal MOCK_TG_PCI_COMMAND=0x6
run normal --sock "$D/normal.sock"
check '[ $RC = 0 ]' "exit 0 (got $RC; $D/normal.err)"
check 'has "$D/normal.err" "exit 0: PCI_COMMAND read 0x0006 (.* ms), wrote 0x0002 (.* ms), read back 0x0002 (.* ms): bus master off"' "the log says read, wrote, read back, with timings"
check '[ "$(last_cmd "$D/normal.mock.log")" = 0x0002 ] && has "$D/normal.mock.log" "PCI_COMMAND=0x0002 after CFG_WRITE"' "the mock's PCI_COMMAND ends 0x0002"
check '[ "$(grep -c "mock: req cmd=" "$D/normal.mock.log")" = 3 ] && grep "mock: req cmd=" "$D/normal.mock.log" | head -1 | grep -q "cmd=3 bar=0 off=0x4 len=2"' "three requests, the first a CFG_READ of PCI_COMMAND"
check 'has "$D/normal.mock.log" "mock: client disconnected" && ! has "$D/normal.mock.log" "SHORT HEADER"' "one session, closed; no short header"

echo "2: already off: the write still goes (unconditional), the value kept but bit 2"
start_mock off MOCK_TG_PCI_COMMAND=0x0402
run off --sock "$D/off.sock"
check '[ $RC = 0 ] && has "$D/off.err" "read 0x0402 .*wrote 0x0402 .*read back 0x0402"' "exit 0, wrote 0x0402 back (got $RC)"
check 'has "$D/off.mock.log" "PCI_COMMAND=0x0402 after CFG_WRITE"' "the write reached the mock"

echo "3: bmstuck: the card keeps bit 2: exit 7"
start_mock stuck MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=bmstuck
run stuck --sock "$D/stuck.sock"
check '[ $RC = 7 ] && has "$D/stuck.err" "exit 7: .*read back 0x0006 .*STILL SET"' "exit 7, said so (got $RC)"

echo "4: server gone: no socket file: exit 3 at the deadline, nothing sent"
run gone --sock "$D/nothing-here.sock" --deadline-ms 600
check '[ $RC = 3 ] && has "$D/gone.err" "exit 3: no connection .*No such file or directory"' "exit 3 (got $RC)"
check '[ $MS -ge 550 ] && [ $MS -lt 3000 ]' "tried until the deadline, not longer ($MS ms)"

echo "5: a stale socket file, nothing listening: exit 3 (ECONNREFUSED, tried again until the deadline)"
start_mock stale
kill -KILL $MPID; wait $MPID 2>/dev/null
check '[ -S "$D/stale.sock" ]' "the socket file is left behind"
run stale --sock "$D/stale.sock" --deadline-ms 500
check '[ $RC = 3 ] && has "$D/stale.err" "Connection refused"' "exit 3, connection refused (got $RC)"

echo "6: the server comes up during the deadline: connected on a later attempt, exit 0"
( sleep 0.4; exec env MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_TRACE=1 "$B/mock_tg" --listen "$D/late.sock" 2>"$D/late.mock.log" ) &
PIDS+=($!)   # the mock itself, once the subshell exec's it
run late --sock "$D/late.sock" --deadline-ms 5000
check '[ $RC = 0 ] && has "$D/late.err" "connected after [0-9]* attempt(s), .* (refused or absent before)"' "exit 0 after more than one attempt (got $RC)"

echo "7: slow server: the first read answered after 1.5 s: exit 0 within the deadline"
start_mock slow MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=stall MOCK_TG_FAULT_ARG=1500
run slow --sock "$D/slow.sock" --deadline-ms 5000
check '[ $RC = 0 ] && [ $MS -ge 1400 ] && [ "$(last_cmd "$D/slow.mock.log")" = 0x0002 ]' "exit 0 after the stall (got $RC in $MS ms)"

echo "8: slow server past the deadline: the first read unanswered: exit 4, nothing written"
start_mock slow2 MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=stall MOCK_TG_FAULT_ARG=3000
run slow2 --sock "$D/slow2.sock" --deadline-ms 700
check '[ $RC = 4 ] && has "$D/slow2.err" "exit 4: connected, but the first read was not answered" && [ $MS -lt 2500 ]' "exit 4 at the deadline (got $RC in $MS ms)"
sleep 2.6
check '! has "$D/slow2.mock.log" "after CFG_WRITE" && [ "$(last_cmd "$D/slow2.mock.log")" = 0x0006 ]' "nothing was written: the mock's PCI_COMMAND is untouched"

echo "9: slow write past --call-ms after being served: exit 8 (bus mastering not known off)"
start_mock slowwr MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=stall MOCK_TG_FAULT_AT=2 MOCK_TG_FAULT_ARG=2000
run slowwr --sock "$D/slowwr.sock" --call-ms 300
check '[ $RC = 8 ] && has "$D/slowwr.err" "exit 8: writing PCI_COMMAND 0x0002 failed" && has "$D/slowwr.err" "NOT known to be off"' "exit 8 (got $RC)"

echo "10: the server ends the session mid-clear (after the read): exit 8"
start_mock eof MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=eof MOCK_TG_FAULT_AT=2
run eof --sock "$D/eof.sock"
check '[ $RC = 8 ]' "exit 8 (got $RC; $D/eof.err)"

echo "10b: the write is refused even though bus master was already off"
start_mock write_refused MOCK_TG_PCI_COMMAND=0x2 MOCK_TG_FAULT=refuse MOCK_TG_FAULT_AT=2
run write_refused --sock "$D/write_refused.sock"
check '[ $RC = 8 ] && has "$D/write_refused.err" "writing PCI_COMMAND.*failed" && [ "$(last_cmd "$D/write_refused.mock.log")" = 0x0002 ]' "a refused write must fail, even if a later read could show off (got $RC)"

echo "11: queued behind another client being served, which never leaves: exit 4 at the deadline, nothing written"
start_mock q1 MOCK_TG_PCI_COMMAND=0x6
hold "$D/q1.sock"
H1=$HPID
run q1 --sock "$D/q1.sock" --deadline-ms 800
check '[ $RC = 4 ] && has "$D/q1.err" "connected after 1 attempt" && has "$D/q1.err" "holds the server.s one queue slot"' "exit 4, connected at once, the slot note (got $RC)"
check '! has "$D/q1.mock.log" "mock: req cmd="' "nothing reached the mock: it was serving the other client all along"
# the closed, queued connection still holds the slot: a second clear is refused until the holder leaves
run q1b --sock "$D/q1.sock" --deadline-ms 300
check '[ $RC = 3 ] && has "$D/q1b.err" "Connection refused"' "a clear right after is refused (the dead connection holds the one slot): exit 3 (got $RC)"
kill -KILL $H1; wait $H1 2>/dev/null

echo "12: queued behind another client that leaves after 0.6 s: served next, exit 0"
start_mock q2 MOCK_TG_PCI_COMMAND=0x6
hold "$D/q2.sock"
H2=$HPID
( sleep 0.6; kill -KILL $H2 ) &
run q2 --sock "$D/q2.sock" --deadline-ms 5000
check '[ $RC = 0 ] && [ $MS -ge 500 ] && [ "$(last_cmd "$D/q2.mock.log")" = 0x0002 ]' "exit 0 once the other client left (got $RC in $MS ms)"

echo "13: queued behind a client being served AND one waiting in the slot: refused, retried, served after both: exit 0"
start_mock q3 MOCK_TG_PCI_COMMAND=0x6
hold "$D/q3.sock"; H3a=$HPID
hold "$D/q3.sock"; H3b=$HPID
( sleep 0.5; kill -KILL $H3a; sleep 0.3; kill -KILL $H3b ) &
run q3 --sock "$D/q3.sock" --deadline-ms 5000
check '[ $RC = 0 ] && has "$D/q3.err" "connected after [0-9]* attempt(s), .* (refused or absent before)" && ! has "$D/q3.err" "connected after 1 attempt"' \
  "exit 0 after refused attempts (the slot was taken) (got $RC)"

echo "14: the server refuses the session (no driver): exit 5, its message logged, nothing written"
start_mock nodrv MOCK_TG_NODRIVER=1
run nodrv --sock "$D/nodrv.sock"
check '[ $RC = 5 ] && has "$D/nodrv.err" "Driver not available"' "exit 5 with server.c's message (got $RC)"

echo "15: config reads 0xffff: exit 6, nothing written"
start_mock ff MOCK_TG_PCI_COMMAND=0xffff
run ff --sock "$D/ff.sock"
check '[ $RC = 6 ] && ! has "$D/ff.mock.log" "after CFG_WRITE"' "exit 6, no write (got $RC)"

echo "16: a reply out of contract (a CFG_READ wider than its size): exit 8, nothing written"
start_mock wide MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=cfgwide
run wide --sock "$D/wide.sock"
check '[ $RC = 8 ] && ! has "$D/wide.mock.log" "after CFG_WRITE"' "exit 8, no write (got $RC; $D/wide.err)"

echo "17: the real socket (a fake TMPDIR's tinygpu.sock): refused without ICUDA_BMCLEAR_REAL_OK=1, cleared with it"
mkdir -p "$D/fake"
start_mock realmock MOCK_TG_PCI_COMMAND=0x6
mv "$D/realmock.sock" "$D/fake/tinygpu.sock"
env -u ICUDA_BMCLEAR_REAL_OK TMPDIR="$D/fake/" ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 "$CLR" --sock "$D/fake/tinygpu.sock" 2>"$D/real1.err"
RC=$?
check '[ $RC = 2 ] && has "$D/real1.err" "refusing: .* is the real TinyGPU server.s socket and ICUDA_BMCLEAR_REAL_OK=1 is not set"' "refused, exit 2, the other two opt-ins do not count (got $RC)"
check '! has "$D/realmock.mock.log" "mock: client connected"' "nothing connected"
env TMPDIR="$D/fake/" ICUDA_BMCLEAR_REAL_OK=1 "$CLR" --sock "$D/fake/tinygpu.sock" 2>"$D/real2.err"
RC=$?
check '[ $RC = 0 ] && has "$D/real2.err" "(the real server.s socket)" && [ "$(last_cmd "$D/realmock.mock.log")" = 0x0002 ]' "with the opt-in: exit 0 (got $RC)"
env TMPDIR="$D/fake/" ICUDA_BMCLEAR_REAL_OK=yes "$CLR" --sock "$D/fake/tinygpu.sock" 2>"$D/real3.err"
RC=$?
check '[ $RC = 2 ]' "the opt-in is exactly 1 (got $RC)"

echo "18: usage: neither or both of --sock/--real, bad numbers: exit 2"
"$CLR" 2>/dev/null; r1=$?
"$CLR" --sock "$D/x.sock" --real 2>/dev/null; r2=$?
"$CLR" --sock "$D/x.sock" --deadline-ms 0 2>/dev/null; r3=$?
"$CLR" --sock "$D/x.sock" --call-ms 12x 2>/dev/null; r4=$?
"$CLR" --sock "$D/x.sock" --deadline-ms 99999999999999999999 2>/dev/null; r5=$?
check '[ "$r1$r2$r3$r4$r5" = 22222 ]' "all exit 2 ($r1$r2$r3$r4$r5)"

echo "19: the source starts, signals and spawns nothing"
check '! grep -vE "^[[:space:]]*//" "$HERE/icudad/bmclear.c" | grep -nE "(^|[^a-z_])(fork|vfork|posix_spawn[a-z_]*|exec[lv][pe]*|system|popen|kill|killpg|unlink|flock)[[:space:]]*\("' \
  "no fork/exec/spawn/kill/unlink/flock call in icudad/bmclear.c (comments aside)"

TG_AFTER=$(pgrep -f '^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server' | tr '\n' ' ')
echo "test-bmclear: TinyGPU server pid(s) before: ${TG_BEFORE:-none}, after: ${TG_AFTER:-none}"
check '[ "$TG_BEFORE" = "$TG_AFTER" ]' "the TinyGPU server's pid is unchanged"
echo "test-bmclear: $checks checks run, $fails failed (logs in $D)"
[ $fails = 0 ] && [ $checks -gt 0 ]
