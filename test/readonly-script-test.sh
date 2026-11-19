#!/bin/bash
# make test-readonly: bench/real-readonly.sh end to end, with mocks standing in for the real server. Each mock
# listens at a fake ${TMPDIR}tinygpu.sock (the TMPDIR given to the script is a fresh directory), so the script, robench
# and icudad all take the real-socket path - and its guard bypass - while the real server's socket is never named.
#   usage: test/readonly-script-test.sh BUILD_DIR
# Prints "N checks run, F failed"; fails unless F is 0 and N is not.
set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
HERE=$(cd "$(dirname "$0")/.." && pwd)
SCRIPT="$HERE/bench/real-readonly.sh"
D=$(mktemp -d /tmp/icuda-rotest.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
MOCKS=()
cleanup() { for p in "${MOCKS[@]}"; do kill -TERM "$p" 2>/dev/null; wait "$p" 2>/dev/null; done; }
trap cleanup EXIT
echo "test-readonly: working in $D"

# start_mock NAME [ENV=VAL ...]: a mock at $D/NAME/tinygpu.sock, started under the normal TMPDIR (the mock refuses to
# listen at its own ${TMPDIR}tinygpu.sock), tracing every request it reads
start_mock() {
  local name=$1; shift
  mkdir -p "$D/$name"
  env MOCK_TG_TRACE=1 "$@" "$B/mock_tg" --listen "$D/$name/tinygpu.sock" 2>"$D/$name.mock.log" &
  MOCKS+=($!)
  for _ in $(seq 1 300); do [ -S "$D/$name/tinygpu.sock" ] && break; sleep 0.01; done
}
# run_script NAME [ENV=VAL ...] -- ARGS...: the script with TMPDIR set to $D/NAME/, so $D/NAME/tinygpu.sock is "real"
run_script() {
  local name=$1; shift
  local envs=()
  while [ "$1" != "--" ]; do envs+=("$1"); shift; done; shift
  env TMPDIR="$D/$name/" ICUDA_BUILD="$B" RO_SERVER_PGREP="mock_tg --listen $D/$name/tinygpu.sock" ${envs[@]+"${envs[@]}"} \
    bash "$SCRIPT" "$@" >"$D/$name.out" 2>&1
}
reqs() { grep -c "mock: req " "$D/$1.mock.log"; }
icudads() { pgrep -f "icudad --readonly --listen $D/$1" | wc -l | tr -d ' '; }

echo "1: the whole script, R=2 N=200 K=4, against a mock at a fake real path"
start_mock ok
check '[ -S "$D/ok/tinygpu.sock" ]' "mock up at the fake real path"
run_script ok ICUDAD_REAL_READONLY_OK=1 -- "$D/ok/tinygpu.sock" "$D/ok-icudad.sock" 2 200 4
rc=$?
check '[ $rc = 0 ]' "script exit 0 (got $rc); output in $D/ok.out"
check 'grep -q "real-readonly: done, all 4 blocks ran to the end" "$D/ok.out"' "all four blocks ran"
for b in direct-1 proxied-1 proxied-2 direct-2; do
  check 'grep -q "^$b: result=ok" "$D/ok.out"' "block $b ended result=ok"
done
check 'grep -q "^direct-1: socket=$D/ok/tinygpu.sock real=1 " "$D/ok.out" && grep -q "^direct-2: socket=$D/ok/tinygpu.sock real=1 " "$D/ok.out"' \
  "the direct blocks' robench took the real-socket path"
check 'grep -q "^proxied-1: socket=$D/ok-icudad.sock real=0 " "$D/ok.out" && grep -q "^proxied-2: socket=$D/ok-icudad.sock real=0 " "$D/ok.out"' \
  "the proxied blocks went through icudad's socket"
OUT=$(sed -n 's/.*results in \(.*\)$/\1/p' "$D/ok.out" | head -1)
check '[ -n "$OUT" ] && [ $(cat "$OUT"/icudad-*.log | grep -c "icudad: readonly: upstream .* is the real server.s socket; allowed by --readonly and ICUDAD_REAL_READONLY_OK=1") = 2 ]' \
  "both icudad runs logged the readonly bypass"
for op in "cfg_read_sync" "mmio_read_sync" "mmio_read_pipelined (k=4)"; do
  check 'grep -q "^| $op | [0-9.]* | [0-9.]* | [0-9.]* | [0-9.]* | [+-][0-9.]* us ([+-][0-9]*%) | [+-][0-9.]* us ([+-][0-9]*%) |$" "$D/ok.out"' "summary row for $op"
done
check 'grep -q "^  *4 chip_id=0x" "$D/ok.out" && grep -q "^  *4 pci_command_before=0x0002" "$D/ok.out" && grep -q "^  *4 pci_command_after=0x0002" "$D/ok.out"' \
  "summary lists the chip id and PCI_COMMAND values, one line per block each"
check 'grep -q "^server_pid_before=[0-9]" "$D/ok.out" && grep -q "^load_before=" "$D/ok.out" && grep -q "^load_after=" "$D/ok.out"' "pid and load recorded"
check '[ "$(sed -n "s/.*cmd=\([0-9]*\) .*/\1/p" "$D/ok.mock.log" | sort -u | tr "\n" " ")" = "1 3 6 " ]' "the mock saw only MAP_BAR, CFG_READ and MMIO_READ"
check '[ $(grep -c "mock: client connected" "$D/ok.mock.log") = 4 ]' "the mock saw four sessions, one per block"
check '[ $(icudads ok) = 0 ]' "no icudad left running"

echo "2: without ICUDAD_REAL_READONLY_OK=1 nothing connects"
n0=$(grep -c "mock: client connected" "$D/ok.mock.log")
cp "$D/ok.out" "$D/ok-full.out"
run_script ok -- "$D/ok/tinygpu.sock" "$D/ok-icudad.sock" 1 50 4
rc=$?
check '[ $rc != 0 ] && grep -q "refusing .*tinygpu.sock: the real TinyGPU server.s socket needs ICUDAD_REAL_READONLY_OK=1" "$D/ok.out"' "script stops, robench refuses (rc $rc)"
run_script ok ICUDAD_REAL_READONLY_OK=yes -- "$D/ok/tinygpu.sock" "$D/ok-icudad.sock" 1 50 4
rc=$?
check '[ $rc != 0 ] && grep -q "refusing" "$D/ok.out"' "ICUDAD_REAL_READONLY_OK=yes is not 1: refused too"
check '[ $(grep -c "mock: client connected" "$D/ok.mock.log") = $n0 ]' "the mock saw no new connection"

echo "3: bus master on at the start: robench exit 3 stops everything after one request"
start_mock bm MOCK_TG_PCI_COMMAND=0x6
run_script bm ICUDAD_REAL_READONLY_OK=1 -- "$D/bm/tinygpu.sock" "$D/bm-icudad.sock" 2 200 4
rc=$?
check '[ $rc != 0 ] && grep -q "ABORT in direct-1: BUS MASTER IS ON (robench exit 3)" "$D/bm.out"' "script aborts on exit 3 (rc $rc)"
check '[ "$(reqs bm)" = 1 ] && grep -q "mock: req cmd=3 bar=0 off=0x4 len=2" "$D/bm.mock.log"' "the mock saw exactly one request, the PCI_COMMAND read ($(reqs bm))"
check '! grep -q "proxied-1" "$D/bm.out" && [ $(icudads bm) = 0 ]' "no proxied block was started; no icudad running"
check 'grep -q "^server_pid_after=" "$D/bm.out" && grep -q "^load_after=" "$D/bm.out" && ! grep -q "SERVER PID CHANGED" "$D/bm.out"' "the after record is printed on the abort, pid unchanged"

echo "4: PCI_COMMAND changes mid-block: robench exit 4 stops everything"
start_mock flip MOCK_TG_FLIP_AFTER=50
run_script flip ICUDAD_REAL_READONLY_OK=1 -- "$D/flip/tinygpu.sock" "$D/flip-icudad.sock" 2 200 4
rc=$?
check '[ $rc != 0 ] && grep -q "ABORT in direct-1: PCI_COMMAND CHANGED during the block (robench exit 4)" "$D/flip.out"' "script aborts on exit 4 (rc $rc)"
check 'grep -q "PCI_COMMAND CHANGED: 0x0002 at the start, 0x0402 now" "$D/flip.out"' "and says loudly what changed"
check '! grep -q "proxied-1" "$D/flip.out" && [ $(icudads flip) = 0 ]' "no proxied block after it; no icudad running"
check 'grep -q "^server_pid_after=" "$D/flip.out" && grep -q "^load_after=" "$D/flip.out"' "the after record is printed on the abort"

echo "5: exit 4 inside a proxied block: the script stops icudad, and nothing runs after"
# the flip lands 50 requests into proxied-1. A whole robench block with N=200, K=4 is: PCI_COMMAND, MAP_BAR, one
# chip-id read, one vendor read, 100 + 200 CFG_READ, 100 + 200 MMIO_READ, (10 + 200) x 4 pipelined, PCI_COMMAND
# again = 1445 requests
start_mock pflip MOCK_TG_FLIP_AFTER=$((1445 + 50))
run_script pflip ICUDAD_REAL_READONLY_OK=1 -- "$D/pflip/tinygpu.sock" "$D/pflip-icudad.sock" 2 200 4
rc=$?
check '[ $rc != 0 ] && grep -q "^direct-1: result=ok" "$D/pflip.out" && grep -q "ABORT in proxied-1: PCI_COMMAND CHANGED" "$D/pflip.out"' "direct-1 passes, proxied-1 aborts on exit 4 (rc $rc)"
check '[ $(icudads pflip) = 0 ]' "icudad was stopped on the abort"
check '! grep -q "proxied-2\|direct-2" "$D/pflip.out"' "nothing ran after the abort"

echo "5b: the server's pid changes mid-run: the script says so (a stand-in process plays the server's pid)"
FAKE_SERVER_TAG="fakeserver-$D"
perl -e 'sleep 600' -- "$FAKE_SERVER_TAG" &
FAKE=$!
MOCKS+=($FAKE)
(
  env TMPDIR="$D/ok/" ICUDA_BUILD="$B" RO_SERVER_PGREP="$FAKE_SERVER_TAG" ICUDAD_REAL_READONLY_OK=1 \
    bash "$SCRIPT" "$D/ok/tinygpu.sock" "$D/ok-icudad.sock" 2 3000 4 >"$D/pid.out" 2>&1
  echo $? >"$D/pid.rc"
) &
SUB=$!
for _ in $(seq 1 3000); do grep -q "^direct-1: result=ok" "$D/pid.out" 2>/dev/null && break; [ -f "$D/pid.rc" ] && break; sleep 0.01; done
kill -TERM "$FAKE" 2>/dev/null
wait "$SUB"   # the script's subshell only: the mocks run on until the end
rc=$(cat "$D/pid.rc" 2>/dev/null || echo missing)
check '[ "$rc" != 0 ] && grep -q "SERVER PID CHANGED" "$D/pid.out" && grep -q "^server_pid_after=" "$D/pid.out"' "pid change stops the run, after record printed (rc $rc)"
check '! grep -q "real-readonly: done" "$D/pid.out"' "and the run does not claim to be done"

echo "6: the server's process is not there: the script refuses to start"
run_script ok ICUDAD_REAL_READONLY_OK=1 RO_SERVER_PGREP="no-such-process-$$-xyz" -- "$D/ok/tinygpu.sock" "$D/ok-icudad.sock" 1 50 4
rc=$?
check '[ $rc != 0 ] && grep -q "no process matches" "$D/ok.out"' "script refuses without a server pid (rc $rc)"

echo "7: the icudad socket may not be the server socket"
run_script ok ICUDAD_REAL_READONLY_OK=1 -- "$D/ok/tinygpu.sock" "$D/ok/tinygpu.sock" 1 50 4
rc=$?
check '[ $rc != 0 ] && grep -q "must not be the server" "$D/ok.out" && [ -S "$D/ok/tinygpu.sock" ]' "refused, and the mock's socket is still there"

echo "test-readonly: $checks checks run, $fails failed (logs in $D)"
[ "$fails" = 0 ] && [ "$checks" -gt 0 ]
