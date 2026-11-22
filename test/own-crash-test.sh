#!/bin/bash
# make test-own-crash: the supervisor (icuda-supervise) on mocks. icudad is killed by SIGKILL, SIGSEGV and SIGABRT while
# a client (card_fakeclient dma) has turned bus mastering on and mapped DMA: the one-shot clear must run at once and
# verify, and the mock must end with bit 2 clear, in a session after icudad's. Then: a forwarded stop (exit 0, no
# clear after), the stop grace (icudad WEDGED on a card that keeps bit 2: SIGKILL, the clear, exit 3), the clear first
# (bus mastering left on before icudad starts), a stop during the clear first, and the setups it refuses.
# Everything runs in a fresh /tmp directory (socket paths must fit sun_path); the only processes it signals are the
# ones it started (mocks, supervisors, the clients), by pid, and icudad by the pid the supervisor logged. The real
# server's socket is never connected to: the one --real case is a refusal before anything connects.
#   usage: test/own-crash-test.sh BUILD_DIR
set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
D=$(mktemp -d /tmp/icuda-owncrash.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
PIDS=()
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"}; do kill -KILL "$p" 2>/dev/null; wait "$p" 2>/dev/null; done; }
trap cleanup EXIT
echo "test-own-crash: working in $D"
for x in mock_tg icudad icuda-bmclear icuda-supervise icuda-supervise-watchfail card_fakeclient; do [ -x "$B/$x" ] || { echo "test-own-crash: $B/$x missing"; exit 1; }; done
TG_BEFORE=$(pgrep -f '^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server' | tr '\n' ' ')
# a killed icudad under ASan/UBSan must die by the signal, not write a sanitizer report about it (test-asan fails on
# any report): its SEGV/ABRT/BUS handlers off for the processes this test starts; every other ASan option is kept
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}handle_segv=0:handle_abort=0:handle_sigbus=0"

has() { grep -q -- "$2" "$1" 2>/dev/null; }
now_ms() { perl -MTime::HiRes=time -e 'printf "%d", time * 1000'; }
last_cmd() { sed -n 's/.*mock: PCI_COMMAND=\(0x[0-9a-f]*\).*/\1/p' "$1" | tail -1; }
wait_for() {   # wait_for FILE PATTERN MS
  local end=$(( $(now_ms) + $3 ))
  while [ "$(now_ms)" -lt $end ]; do has "$1" "$2" && return 0; sleep 0.05; done
  return 1
}
start_mock() {   # start_mock NAME [ENV=VAL ...]
  local name=$1; shift
  env MOCK_TG_TRACE=1 "$@" "$B/mock_tg" --listen "$D/$name.sock" 2>"$D/$name.mock.log" &
  MPID=$!; PIDS+=($MPID)
  for _ in $(seq 1 300); do [ -S "$D/$name.sock" ] && break; sleep 0.01; done
}
sup() {   # sup NAME [SUPERVISOR ARGS...] -- [ICUDAD ARGS...]: in the background, its log in $D/NAME.sup.log
  local name=$1; shift
  "$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --sock "$D/$name.sock" "$@" 2>"$D/$name.sup.log" &
  SPID=$!; PIDS+=($SPID)
}
icudad_pid() { sed -n 's/.*icudad started, pid \([0-9]*\).*/\1/p' "$1" | head -1; }
wait_exit() {   # wait_exit PID MS: its status in ST (124 if it did not exit in time)
  local end=$(( $(now_ms) + $2 ))
  while [ "$(now_ms)" -lt $end ]; do kill -0 "$1" 2>/dev/null || { wait "$1"; ST=$?; return 0; }; sleep 0.05; done
  ST=124; return 1
}
# the line numbers in the mock's log: icudad's session ends, then the clear's session's write (the order the checks need)
line_of() { grep -n -- "$2" "$1" 2>/dev/null | head -1 | cut -d: -f1; }
line_after() { awk -v n="$2" -v p="$3" 'NR > n && index($0, p) { print NR; exit }' "$1"; }

# ---- the gap this closes: icudad killed with no supervisor leaves the card with bus mastering on ----
echo "BASELINE: icudad alone, SIGKILLed while the client runs with bus mastering on: nobody clears"
start_mock base
"$B/icudad" --listen "$D/base.i.sock" --upstream "$D/base.sock" 2>"$D/base.icudad.log" &
IP=$!; PIDS+=($IP)
for _ in $(seq 1 300); do [ -S "$D/base.i.sock" ] && break; sleep 0.01; done
TINYNV_SOCKET="$D/base.i.sock" "$B/card_fakeclient" dma > "$D/base.client.out" 2>/dev/null &
CPID=$!; PIDS+=($CPID)
wait_for "$D/base.client.out" "running" 5000
kill -KILL $IP; wait $IP 2>/dev/null
sleep 0.5
check 'has "$D/base.mock.log" "BUS MASTER ON" && [ "$(last_cmd "$D/base.mock.log")" = 0x0006 ] && [ "$(grep -c "mock: client connected" "$D/base.mock.log")" = 1 ]' \
  "the mock is left with bus mastering on and nobody comes to clear it (the panic stand-in)"
kill -KILL $CPID 2>/dev/null; wait $CPID 2>/dev/null; kill $MPID; wait $MPID 2>/dev/null

# ---- icudad killed under the supervisor, a client mid-"decode" with bus mastering on and DMA mapped ----
for sig in KILL SEGV ABRT; do
  n=crash$sig
  echo "$sig: icudad killed while the client runs with bus mastering on"
  start_mock $n
  sup $n -- "$B/icudad" --listen "$D/$n.i.sock"
  wait_for "$D/$n.sup.log" "icudad started, pid" 3000
  IP=$(icudad_pid "$D/$n.sup.log")
  for _ in $(seq 1 300); do [ -S "$D/$n.i.sock" ] && break; sleep 0.01; done
  TINYNV_SOCKET="$D/$n.i.sock" "$B/card_fakeclient" dma > "$D/$n.client.out" 2>"$D/$n.client.err" &
  CPID=$!; PIDS+=($CPID)
  wait_for "$D/$n.client.out" "running" 5000
  check 'has "$D/$n.mock.log" "PCI_COMMAND=0x0006 after CFG_WRITE" && [ "$(last_cmd "$D/$n.mock.log")" = 0x0006 ]' "$sig: bus mastering is on before the kill"
  check '[ -n "$IP" ] && kill -0 "$IP" 2>/dev/null && [ "$(ps -o ppid= -p "$IP" | tr -d " ")" = "$SPID" ]' "$sig: icudad (pid $IP) is the supervisor's child"
  [ -n "$IP" ] && kill -$sig "$IP"
  wait_exit $SPID 30000
  check '[ $ST = 1 ]' "$sig: the supervisor exits 1, the clear verified (got $ST; $D/$n.sup.log)"
  check 'has "$D/$n.sup.log" "after observing icudad (pid $IP) died of SIG$sig"' "$sig: it logged how icudad ended"
  MS=$(sed -n 's/.*one-shot clear started (pid [0-9]*) \([0-9]*\) ms after observing icudad.*/\1/p' "$D/$n.sup.log" | head -1)
  check '[ -n "$MS" ] && [ "$MS" -lt 200 ]' "$sig: dispatch took less than 200 ms after death was observed (${MS:-none} ms)"
  check 'has "$D/$n.sup.log" "one-shot clear exited 0" && has "$D/$n.sup.log" "read bus master back off: exiting 1"' "$sig: the clear exited 0, bus master read back off"
  E=$(line_of "$D/$n.mock.log" "BUS MASTER ON")
  W=$(line_after "$D/$n.mock.log" "${E:-0}" "PCI_COMMAND=0x0002 after CFG_WRITE")
  check '[ -n "$E" ] && [ -n "$W" ] && [ "$(last_cmd "$D/$n.mock.log")" = 0x0002 ]' \
    "$sig: icudad's session ended with bus master on (expected: it was killed), then the clear's session wrote 0x0002, and the mock ends 0x0002"
  check '[ "$(grep -c "mock: client connected" "$D/$n.mock.log")" = 3 ]' "$sig: three sessions: the clear first, icudad's, the clear after"
  kill -KILL $CPID 2>/dev/null; wait $CPID 2>/dev/null
  kill $MPID; wait $MPID 2>/dev/null
done

echo "TERM: a stop to the supervisor is passed on; icudad clears and exits 0; no clear after it"
start_mock term
sup term -- "$B/icudad" --listen "$D/term.i.sock"
wait_for "$D/term.sup.log" "icudad started, pid" 3000
for _ in $(seq 1 300); do [ -S "$D/term.i.sock" ] && break; sleep 0.01; done
TINYNV_SOCKET="$D/term.i.sock" "$B/card_fakeclient" dma > "$D/term.client.out" 2>/dev/null &
CPID=$!; PIDS+=($CPID)
wait_for "$D/term.client.out" "running" 5000
kill -TERM $SPID
wait_exit $SPID 20000
check '[ $ST = 0 ]' "the supervisor exits 0 (got $ST; $D/term.sup.log)"
check 'has "$D/term.sup.log" "SIGTERM received: passed on to icudad" && has "$D/term.sup.log" "exited 0: its own verified clear"' "passed on; icudad's own clear"
check '[ "$(grep -c "one-shot clear started" "$D/term.sup.log")" = 1 ]' "only the clear first ran, none after"
check '! has "$D/term.mock.log" "BUS MASTER ON" && [ "$(last_cmd "$D/term.mock.log")" = 0x0002 ]' "no session ended with bus master on"
kill -KILL $CPID 2>/dev/null; wait $CPID 2>/dev/null; kill $MPID; wait $MPID 2>/dev/null

echo "SUPERVISOR DEATH: its child detects the loss, stops serving and clears its own session"
start_mock orphan
sup orphan -- "$B/icudad" --confirm-start --listen "$D/orphan.i.sock"
wait_for "$D/orphan.sup.log" "icudad started, pid" 3000
IP=$(icudad_pid "$D/orphan.sup.log")
for _ in $(seq 1 300); do [ -S "$D/orphan.i.sock" ] && break; sleep 0.01; done
TINYNV_SOCKET="$D/orphan.i.sock" "$B/card_fakeclient" dma > "$D/orphan.client.out" 2>/dev/null &
CPID=$!; PIDS+=($CPID)
wait_for "$D/orphan.client.out" "running" 5000
check '[ -n "$IP" ] && [ "$(ps -o ppid= -p "$IP" | tr -d " ")" = "$SPID" ] && [ "$(last_cmd "$D/orphan.mock.log")" = 0x0006 ]' "the supervised child is active with bus mastering on"
kill -KILL "$SPID"; wait "$SPID" 2>/dev/null
wait_for "$D/orphan.sup.log" "supervisor exited" 3500
wait_for "$D/orphan.sup.log" "bus master off and read back; closing the upstream" 3500
check 'has "$D/orphan.sup.log" "supervisor exited" && [ "$(last_cmd "$D/orphan.mock.log")" = 0x0002 ] && ! has "$D/orphan.mock.log" "BUS MASTER ON"' "orphan detects the death and clears before its session ends"
# If a regression leaves this test's child alive, identify it by its private listen path before cleanup.
case "$(ps -ww -o command= -p "$IP" 2>/dev/null)" in
  *"$B/icudad"*"$D/orphan.i.sock"*) kill -KILL "$IP" 2>/dev/null ;;
esac
kill -KILL "$CPID" 2>/dev/null; wait "$CPID" 2>/dev/null
kill "$MPID"; wait "$MPID" 2>/dev/null

echo "GRACE: icudad WEDGED on a card that keeps bit 2: the grace runs out, SIGKILL, the clear (exit 7), exit 3"
start_mock grace MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=bmstuck
ICUDAD_RETRY_MS=200 ICUDAD_RETRY_MAX_MS=400 sup grace --grace-s 2 --clear-deadline-ms 2000 --no-clear-first -- "$B/icudad" --listen "$D/grace.i.sock"
wait_for "$D/grace.sup.log" "icudad started, pid" 3000
IP=$(icudad_pid "$D/grace.sup.log")
for _ in $(seq 1 300); do [ -S "$D/grace.i.sock" ] && break; sleep 0.01; done
TINYNV_SOCKET="$D/grace.i.sock" "$B/card_fakeclient" early > /dev/null 2>&1 &
CPID=$!; PIDS+=($CPID)
sleep 0.5; kill -KILL $CPID 2>/dev/null; wait $CPID 2>/dev/null   # its teardown's clear cannot clear bit 2: WEDGED
sleep 0.5
T0=$(now_ms); kill -TERM $SPID
wait_exit $SPID 20000
DT=$(( $(now_ms) - T0 ))
check '[ $ST = 3 ]' "the supervisor exits 3: the clear did not confirm (got $ST; $D/grace.sup.log)"
check 'has "$D/grace.sup.log" "STOP GRACE OVER: icudad (pid $IP)" && ! kill -0 "$IP" 2>/dev/null' "the grace ran out; icudad was SIGKILLed"
check '[ $DT -ge 1900 ] && [ $DT -lt 12000 ]' "after the 2 s grace, not before, and the clear bounded ($DT ms)"
check 'grep -q "one-shot clear exited 7" "$D/grace.sup.log"' "the clear said bit 2 is still set (exit 7)"
kill $MPID; wait $MPID 2>/dev/null

echo "FIRST: bus mastering on before icudad starts: the clear first clears it, then icudad starts"
start_mock first MOCK_TG_PCI_COMMAND=0x6
sup first -- "$B/icudad" --listen "$D/first.i.sock"
wait_for "$D/first.sup.log" "icudad started, pid" 5000
C=$(line_of "$D/first.sup.log" "one-shot clear exited 0"); S=$(line_of "$D/first.sup.log" "icudad started")
check '[ -n "$C" ] && [ -n "$S" ] && [ "$C" -lt "$S" ] && has "$D/first.mock.log" "PCI_COMMAND=0x0002 after CFG_WRITE"' "cleared (0x0006 -> 0x0002) before icudad started"
# The supervisor's spawn log is not readiness: the child can still have default SIGTERM handling, especially under ASan.
for _ in $(seq 1 300); do [ -S "$D/first.i.sock" ] && break; sleep 0.01; done
check '[ -S "$D/first.i.sock" ]' "icudad is ready to handle a stop"
kill -TERM $SPID; wait_exit $SPID 10000
check '[ $ST = 0 ]' "and a stop then exits 0 (got $ST)"
kill $MPID; wait $MPID 2>/dev/null

echo "STOP DURING THE CLEAR FIRST: the clear finishes, icudad is never started, exit 0"
start_mock sfirst MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=stall MOCK_TG_FAULT_AT=1 MOCK_TG_FAULT_ARG=1000
sup sfirst -- "$B/icudad" --listen "$D/sfirst.i.sock"
wait_for "$D/sfirst.sup.log" "one-shot clear started" 3000
sleep 0.2; kill -TERM $SPID
wait_exit $SPID 15000
check '[ $ST = 0 ] && has "$D/sfirst.sup.log" "came before icudad started: not starting it"' "exit 0, icudad not started (got $ST)"
check 'has "$D/sfirst.sup.log" "SIGTERM received while the clear runs: noted" && has "$D/sfirst.sup.log" "one-shot clear exited 0"' "the clear finished first"
check '! has "$D/sfirst.sup.log" "icudad started, pid" && [ ! -S "$D/sfirst.i.sock" ]' "icudad never ran"
kill $MPID; wait $MPID 2>/dev/null

echo "REFUSALS: nothing is started"
echo "STOP DURING FAILED FIRST CLEAR: never report a verified clean stop"
start_mock sfail MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=stall MOCK_TG_FAULT_AT=1 MOCK_TG_FAULT_ARG=2000
sup sfail --clear-deadline-ms 700 -- "$B/icudad" --listen "$D/sfail.i.sock"
wait_for "$D/sfail.sup.log" "one-shot clear started" 3000
kill -TERM "$SPID"
wait_exit "$SPID" 10000
check '[ "$ST" = 3 ] && ! has "$D/sfail.sup.log" "icudad started, pid"' "a stop during a failed first clear exits 3 without starting icudad (got $ST)"
kill "$MPID"; wait "$MPID" 2>/dev/null

echo "FAILED FIRST CLEAR: never start another child when the upstream clear is unverified"
start_mock firstbad MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=bmstuck
sup firstbad --clear-deadline-ms 700 -- "$B/icudad" --listen "$D/firstbad.i.sock"
wait_exit "$SPID" 3500
check '[ "$ST" = 3 ] && ! has "$D/firstbad.sup.log" "icudad started, pid" && [ ! -S "$D/firstbad.i.sock" ]' "failed startup clear exits 3 without spawning icudad (got $ST)"
if [ "$ST" = 124 ]; then
  IP=$(icudad_pid "$D/firstbad.sup.log")
  [ -n "$IP" ] && kill -KILL "$IP" 2>/dev/null
  kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
fi
kill "$MPID"; wait "$MPID" 2>/dev/null

echo "BUSY STARTUP: a queued first clear must not start a second icudad"
start_mock busy
"$B/icudad" --listen "$D/busy.old.sock" --upstream "$D/busy.sock" 2>"$D/busy.old.log" &
OLD=$!; PIDS+=($OLD)
for _ in $(seq 1 300); do [ -S "$D/busy.old.sock" ] && break; sleep 0.01; done
sup busy --clear-deadline-ms 700 -- "$B/icudad" --listen "$D/busy.new.sock"
wait_exit "$SPID" 3500
check '[ "$ST" = 3 ] && ! has "$D/busy.sup.log" "icudad started, pid" && [ ! -S "$D/busy.new.sock" ] && kill -0 "$OLD" 2>/dev/null' "busy startup fails closed while the old session remains live (got $ST)"
if [ "$ST" = 124 ]; then
  IP=$(icudad_pid "$D/busy.sup.log")
  [ -n "$IP" ] && kill -KILL "$IP" 2>/dev/null
  kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
fi
kill -TERM "$OLD" 2>/dev/null; wait "$OLD" 2>/dev/null
kill "$MPID"; wait "$MPID" 2>/dev/null

echo "WATCH REGISTRATION FAILURE: keep processing stop signals and bounded child exits"
start_mock watchfail
"$B/icuda-supervise-watchfail" --bmclear "$B/icuda-bmclear" --sock "$D/watchfail.sock" --no-clear-first --grace-s 1 --clear-deadline-ms 700 -- "$B/icudad" --listen "$D/watchfail.i.sock" 2>"$D/watchfail.sup.log" &
SPID=$!; PIDS+=($SPID)
wait_for "$D/watchfail.sup.log" "icudad started, pid" 3000
IP=$(icudad_pid "$D/watchfail.sup.log")
for _ in $(seq 1 300); do [ -S "$D/watchfail.i.sock" ] && break; sleep 0.01; done
kill -TERM "$SPID"
wait_exit "$SPID" 3500
check '[ "$ST" = 0 ] && has "$D/watchfail.sup.log" "SIGTERM received: passed on to icudad"' "failed process watch still forwards stop and reaps child (got $ST)"
if [ "$ST" = 124 ]; then
  # Both were started by this test; do not leave an unsupervised mock child behind on the red implementation.
  [ -n "$IP" ] && kill -KILL "$IP" 2>/dev/null
  kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
fi
kill "$MPID"; wait "$MPID" 2>/dev/null

echo "WATCH REGISTRATION FAILURE AFTER CHILD DEATH: the helper is still reaped promptly"
start_mock watchkill
"$B/icuda-supervise-watchfail" --bmclear "$B/icuda-bmclear" --sock "$D/watchkill.sock" --no-clear-first --clear-deadline-ms 700 -- "$B/icudad" --listen "$D/watchkill.i.sock" 2>"$D/watchkill.sup.log" &
SPID=$!; PIDS+=($SPID)
wait_for "$D/watchkill.sup.log" "icudad started, pid" 3000
IP=$(icudad_pid "$D/watchkill.sup.log")
for _ in $(seq 1 300); do [ -S "$D/watchkill.i.sock" ] && break; sleep 0.01; done
[ -n "$IP" ] && kill -KILL "$IP"
wait_exit "$SPID" 3500
check '[ "$ST" = 1 ] && has "$D/watchkill.sup.log" "one-shot clear exited 0"' "unwatched helper exit is polled and verified (got $ST)"
if [ "$ST" = 124 ]; then kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null; fi
kill "$MPID"; wait "$MPID" 2>/dev/null

start_mock ref
"$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --sock "$D/ref.sock" -- "$B/icudad" --listen "$D/ref.i.sock" --upstream "$D/other.sock" 2>"$D/ref1.log"; r1=$?
ICUDAD_UPSTREAM="$D/other.sock" "$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --sock "$D/ref.sock" -- "$B/icudad" --listen "$D/ref.i.sock" 2>"$D/ref2.log"; r2=$?
env -u ICUDA_BMCLEAR_REAL_OK "$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --real -- "$B/icudad" --listen "$D/ref.i.sock" 2>"$D/ref3.log"; r3=$?
"$B/icuda-supervise" --bmclear "$D/no-such-clear" --sock "$D/ref.sock" -- "$B/icudad" --listen "$D/ref.i.sock" 2>"$D/ref4.log"; r4=$?
"$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --sock "$D/ref.sock" 2>"$D/ref5.log"; r5=$?
"$B/icudad" --supervisor-pid "$PPID" --listen "$D/ref.i.sock" --upstream "$D/ref.sock" 2>"$D/ref6.log"; r6=$?
check '[ "$r1$r2$r3$r4$r5" = 22222 ]' "all exit 2 ($r1$r2$r3$r4$r5)"
check 'has "$D/ref1.log" "carry --upstream" && has "$D/ref2.log" "ICUDAD_UPSTREAM is set" && has "$D/ref3.log" "ICUDA_BMCLEAR_REAL_OK=1 is not set" && has "$D/ref4.log" "is not executable"' "each says why"
check '[ "$r6" = 1 ] && has "$D/ref6.log" "cannot watch supervisor" && [ ! -S "$D/ref.i.sock" ]' "a mismatched supervisor is refused before listening"
check '! has "$D/ref.mock.log" "mock: client connected"' "nothing connected to the server"
kill $MPID; wait $MPID 2>/dev/null

TG_AFTER=$(pgrep -f '^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server' | tr '\n' ' ')
check '[ "$TG_BEFORE" = "$TG_AFTER" ]' "TinyGPU.app's server untouched (pids before: '${TG_BEFORE}', after: '${TG_AFTER}')"
echo "test-own-crash: $checks checks run, $fails failed (logs in $D)"
[ $fails = 0 ] && [ $checks -gt 0 ]
