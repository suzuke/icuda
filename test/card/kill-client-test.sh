#!/bin/bash
# make test-card-mock: test/card/kill-client.sh end to end on mocks. Each case gets a mock_tg listening at a fake
# ${TMPDIR}tinygpu.sock (the script runs with TMPDIR set to the case's fresh directory), so the script, icudad --card
# and robench all take the real-socket path and its opt-ins, while the real server's socket is never named. The client
# is build/card_fakeclient (test/card/fakeclient.c) in place of iCuda's llama-simple; iCuda's preflight, the
# server pgrep and the GPU-process pgrep are stubs; there is no kernel log. Nothing here touches TinyGPU.app. Cases run
# the script with --foreground, except case 17, which launches it detached as the real run does and kills the launcher.
#   usage: test/card/kill-client-test.sh BUILD_DIR
# Prints "N checks run, F failed"; fails unless F is 0 and N is not.
set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
HERE=$(cd "$(dirname "$0")/../.." && pwd)
CUBIN_KERNELS=${SHIM_CUBIN_DIR:-${ICUDA_OUT:-$HERE/build/cuda}/shim-cubins}/shim/kernels
bash "$HERE/toolchain/verify-cubins.sh" --root "${CUBIN_KERNELS%/shim/kernels}" >/dev/null || exit 1
SCRIPT="$HERE/test/card/kill-client.sh"
D=$(mktemp -d /tmp/icuda-cardtest.XXXXXX)
AUTODEST=$HERE/models/.kill-client-test.$$
Q4_CASE=${3:-all}
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
PIDS=()
cleanup() {
  # this run's own processes only: its mocks and decoys, and an icudad left WEDGED on purpose (case 3), by its socket
  for p in ${PIDS[@]+"${PIDS[@]}"}; do kill -KILL "$p" 2>/dev/null; wait "$p" 2>/dev/null; done
  pkill -KILL -f "icudad --card --listen /tmp/icuda-card\..* --upstream $D/" 2>/dev/null
  # stage 3's pair, if a case left it (patterns anchored to this run's directory: nothing else can match)
  pkill -KILL -f "icuda-supervise --bmclear .* --sock $D/" 2>/dev/null
  pkill -KILL -f "icudad --card --confirm-start --listen /tmp/icuda-card\..* --upstream $D/" 2>/dev/null
  rm -rf -- "$AUTODEST"
  # the private icudad socket directories this run's scripts named (a stopped run leaves its own in place)
  sleep 0.2
  cat "$D"/*.out "$D"/*/logs/*/run.log 2>/dev/null | sed -n 's|.*icudad socket \(/tmp/icuda-card\.[A-Za-z0-9]\{6\}\)/icudad.sock.*|\1|p' | sort -u |
    while read -r l; do rm -f "$l/icudad.sock"; rmdir "$l" 2>/dev/null; done
}
trap cleanup EXIT
echo "test-card-mock: working in $D"
# These fixtures are passed only to the fake-socket runs; none contains NVIDIA data.
mkdir -p "$D/fw/nvidia" "$D/mbrepo"
: > "$D/qwen2.5-0.5b-instruct-q8_0.gguf"
git init -q "$D/mbrepo" || exit 1
git -C "$D/mbrepo" -c core.hooksPath=/dev/null -c commit.gpgsign=false -c user.name=fixture -c user.email=fixture@example.invalid commit -q --allow-empty -m fixture || exit 1
MB_COMMIT=$(git -C "$D/mbrepo" rev-parse --short=7 HEAD) || exit 1
for x in mock_tg icudad robench card_fakeclient icuda-supervise icuda-bmclear; do [ -x "$B/$x" ] || { echo "test-card-mock: $B/$x missing"; exit 1; }; done

# a preflight stand-in: records the TINYNV_/ICUDAD_ environment it was given, and says OK or ABORT per call
# (PLAN: "ok", "abort", or "ok-then-abort")
make_preflight() {
  local name=$1 plan=$2 f="$D/$1/preflight.sh"
  mkdir -p "$D/$name"
  cat > "$f" <<EOF
#!/bin/sh
n=\$(cat "$D/$name/pf.count" 2>/dev/null || echo 0); n=\$((n + 1)); echo \$n > "$D/$name/pf.count"
{ echo "call \$n"; env | grep -E '^(TINYNV_|ICUDAD_)'; } >> "$D/$name/pf-env.txt"
echo "== fake preflight (call \$n) =="
case "$plan:\$n" in
  ok:*|ok-then-abort:1) echo "   DART error data absent, no snapshot: clean"; echo "VERDICT: OK to proceed (one GPU step at a time)" ;;
  *) echo "   DART ERROR DATA PRESENT"; echo "VERDICT: ABORT - do not touch the GPU [new DART error data]"; exit 1 ;;
esac
EOF
}
# start_mock NAME [ENV=VAL ...]: a tracing mock at $D/NAME/tinygpu.sock, started under the normal TMPDIR (the mock
# refuses its own ${TMPDIR}tinygpu.sock)
start_mock() {
  local name=$1; shift
  mkdir -p "$D/$name"
  env MOCK_TG_TRACE=1 "$@" "$B/mock_tg" --listen "$D/$name/tinygpu.sock" 2>"$D/$name.mock.log" &
  PIDS+=($!)
  for _ in $(seq 1 300); do [ -S "$D/$name/tinygpu.sock" ] && break; sleep 0.01; done
}
# run_script NAME [ENV=VAL ...] -- ARGS...: the script with the case's fake TMPDIR and the test-only stubs
run_script() {
  local name=$1; shift
  local envs=() modelenv=(KC_TEST_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf") e
  while [ "$1" != "--" ]; do envs+=("$1"); shift; done; shift
  for e in ${envs[@]+"${envs[@]}"}; do case "$e" in KC_TEST_MODEL_DEST=*) modelenv=();; esac; done
  [ -f "$D/$name/preflight.sh" ] || make_preflight "$name" ok
  env TMPDIR="$D/$name/" ICUDA_BUILD="$B" KC_TEST_FW_DIR="$D/fw" ${modelenv[@]+"${modelenv[@]}"} KC_LOGROOT="$D/$name/logs" KC_PREFLIGHT="$D/$name/preflight.sh" \
    KC_SERVER_PGREP="mock_tg --listen $D/$name/tinygpu.sock" KC_GPU_PGREP="kc-fake-gpu-$name-$$" KC_FAKE_CLIENT="$B/card_fakeclient" \
    KC_KERNLOG=0 KC_TRIGGER_BYTES=300 KC_KILL_MIN_MS=200 KC_KILL_MAX_MS=500 \
    ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 ${envs[@]+"${envs[@]}"} \
    bash "$SCRIPT" "$@" $([ "${RUN_DETACH:-0}" = 1 ] || echo --foreground) >"$D/$name.out" 2>&1 &
  SPID=$!
  [ "${RUN_BG:-0}" = 1 ] || wait $SPID
}
logdir() { ls -d "$D/$1"/logs/card-fault-* 2>/dev/null | head -1; }
conns() { grep -c "mock: client connected" "$D/$1.mock.log"; }
icudads() { pgrep -f "icudad --card --listen /tmp/icuda-card\..* --upstream $D/$1/tinygpu.sock" | wc -l | tr -d ' '; }
has() { grep -q -- "$2" "$1" 2>/dev/null; }

if [ "${2:-}" != --q4-only ]; then
echo "1: the whole run against a mock at a fake real path: bus master on, DMA mapped, SIGKILL mid-writes: PASS"
start_mock ok
run_script ok KC_FAKE_MODE=dma -- --owner-present
rc=$?
L=$(logdir ok)
check '[ $rc = 0 ] && has "$D/ok.out" "VERDICT: PASS"' "exit 0 and PASS (got $rc); output in $D/ok.out"
check 'has "$D/ok.out" "kill reached a live client:              yes"' "the kill reached a live client"
check 'has "$D/ok.out" "bus master on at the kill (icudad read): yes (0x0006 -> 0x0002); a bus-master-on write was seen before it: yes"' \
  "bus master was on at the kill, from the client's own write, and cleared"
check '[ -n "$L" ] && has "$L/icudad.log" "card: upstream $D/ok/tinygpu.sock is the real server.s socket; allowed by --card and ICUDAD_REAL_CARD_OK=1"' \
  "icudad took the fake real upstream under --card and said so"
check 'has "$L/icudad.log" "CFG_WRITE PCI_COMMAND <- 0x6 (size 2, bus master on)" && has "$D/ok.mock.log" "mock: PCI_COMMAND=0x0006 after CFG_WRITE"' \
  "the client turned bus mastering on through icudad, on the mock"
check 'has "$L/icudad.log" "client 2 gone" && has "$L/icudad.log" "clear: PCI_COMMAND read 0x0006" && has "$L/icudad.log" "teardown of client 2 done"' \
  "icudad's teardown of the killed client: cleared from 0x0006 and done"
check 'has "$L/icudad.log" "recycling the upstream session 1" && has "$L/icudad.log" "upstream session 2: connected before session 1 closed" && has "$L/icudad.log" "upstream session 2 confirmed in"' \
  "the session with DMA mapped was recycled after the clear, the next one connected first and confirmed (the stop's clear then runs on session 2)"
check 'has "$L/icudad.log" "SIGTERM: bus master off and read back; closing the upstream and exiting 0" && has "$D/ok.out" "exited 0; clear on the stop verified: yes"' \
  "SIGTERM: icudad cleared again and exited 0"
check '! has "$D/ok.mock.log" "BUS MASTER ON"' "no mock session ended with bus mastering on (the panic stand-in)"
check '[ "$(conns ok)" = 3 ]' "the mock saw three sessions: icudad's first (probe and client), icudad's recycled one, robench's direct read ($(conns ok))"
check 'has "$L/after-read.txt" "real=1" && has "$L/after-read.txt" "pci_command_before=0x0002" && has "$D/ok.out" "bit 2 clear: yes"' \
  "the independent read took the real-socket path and shows bit 2 clear"
check 'has "$L/probe.txt" "pci_command_before=0x0002" && grep -q "teardown of client 1 done" "$L/icudad.log"' "the probe through icudad (client 1) read the baseline, and icudad tore it down"
check 'has "$L/client.err" "libtinynv: TINYNV_WATCHDOG=0: no watchdog" && has "$D/ok.out" "client exit status 137 (SIGKILL)"' \
  "the client saw the safety switches off, and died of the SIGKILL"
check '[ -f "$D/ok/pf-env.txt" ] && [ "$(grep -c "^call" "$D/ok/pf-env.txt")" = 2 ] && ! grep -q "^TINYNV_\|^ICUDAD_REAL" "$D/ok/pf-env.txt"' \
  "preflight ran before and after, and saw neither the client's TINYNV_ switches nor the opt-ins (nothing exported globally)"
check 'has "$D/ok.out" "timings:" && grep -q "^  clear: PCI_COMMAND read 0x0006 (.* ms), wrote 0x0002 (.* ms), read back 0x0002 (.* ms): bus master off" "$D/ok.out" && grep -q "^  teardown of client 2 done in .* ms" "$D/ok.out"' \
  "the timings are printed"
check 'has "$D/ok.out" "TinyGPU server pid before: " && has "$D/ok.out" "TinyGPU server pid after: " && has "$D/ok.out" "unchanged: yes"' "the server pid is recorded before and after"
check '[ -f "$L/run.log" ] && has "$L/run.log" "VERDICT: PASS"' "run.log in the timestamped directory"
check 'has "$L/DONE" "exit=0" && has "$L/DONE" "VERDICT: PASS" && [ -s "$L/run.pid" ]' "DONE carries the exit status and the verdict; run.pid written"
check 'has "$D/ok.out" "gates before the kill: all met (pairing (a) (b) (c) hold)" && has "$D/ok.out" "lsof: server " && has "$D/ok.out" "SIGKILL sent to the client (pid [0-9]*): kill exit 0"' \
  "the socket pairing was checked with lsof and held; kill -KILL succeeded"
check 'has "$D/ok.out" "client exit status:                      137"' "the result shows the client died of the SIGKILL"
check 'has "$L/client.err" "card_fakeclient: env TINYGPU_APP=/nonexistent/icuda-card-test/TinyGPU" && has "$L/client.err" "card_fakeclient: env TINYNV_SOCKET=/tmp/icuda-card."' \
  "the client got icudad's socket and a TINYGPU_APP that starts nothing"
LDIR=$(sed -n 's/.*icudad socket \(\/tmp\/icuda-card\.[A-Za-z0-9]*\)\/icudad.sock.*/\1/p' "$L/run.log" | head -1)
check '[ "$(icudads ok)" = 0 ] && [ -n "$LDIR" ] && [ ! -e "$LDIR" ]' "no icudad left running, its private socket directory removed ($LDIR)"

echo "2: the client killed before it turns bus mastering on (reads only, nothing mapped): INCONCLUSIVE, rerun; bit 2 clear"
start_mock early
run_script early KC_FAKE_MODE=early -- --owner-present
rc=$?
L=$(logdir early)
check '[ $rc = 2 ] && has "$D/early.out" "VERDICT: INCONCLUSIVE (bus master was OFF when icudad read it after the kill (0x0002).*: rerun"' \
  "exit 2, INCONCLUSIVE with rerun: the clear was not tested against a mastering card (got $rc)"
check 'has "$D/early.out" "SIGKILL sent to the client" && has "$D/early.out" "client exit status 137"' "the kill itself went through"
check 'has "$D/early.out" "bus master on at the kill (icudad read): no (0x0002 -> 0x0002); a bus-master-on write was seen before it: no"' \
  "says bus mastering was off at the kill and never written on"
check 'has "$L/icudad.log" "clear: PCI_COMMAND read 0x0002 (.*), wrote 0x0002" && ! has "$L/icudad.log" "recycling"' "icudad still cleared (unconditionally); nothing mapped, no recycle"
check 'has "$L/after-read.txt" "pci_command_before=0x0002" && ! has "$D/early.mock.log" "BUS MASTER ON" && [ "$(icudads early)" = 0 ]' "bit 2 clear afterwards; no icudad left"

echo "3: a card that will not stop mastering (mock bmstuck): FAIL, icudad left WEDGED, operator steps, nothing more sent"
start_mock stuck MOCK_TG_FAULT=bmstuck
run_script stuck KC_FAKE_MODE=dma -- --owner-present
rc=$?
L=$(logdir stuck)
check '[ $rc = 1 ] && has "$D/stuck.out" "VERDICT: FAIL" && has "$D/stuck.out" "icudad is WEDGED"' "exit 1, FAIL, because icudad is WEDGED (got $rc)"
check 'has "$D/stuck.mock.log" "mock: PCI_COMMAND=0x0006 after CFG_WRITE" && has "$D/stuck.mock.log" "FAULT bmstuck"' "the client's write turned bus mastering on; the clear was ignored"
check 'has "$D/stuck.out" "==== OPERATOR STEPS" && has "$D/stuck.out" "Leave icudad running" && grep -qF "ICUDA_BMCLEAR_REAL_OK=1 $B/icuda-bmclear --sock $D/stuck/tinygpu.sock" "$D/stuck.out"' "the operator steps are printed"
check '[ "$(icudads stuck)" = 1 ]' "icudad is left running"
check 'has "$(logdir stuck)/DONE" "exit=1" && has "$(logdir stuck)/DONE" "STOPPED: icudad is WEDGED"' "DONE says it stopped, and why"
check '! has "$L/icudad.log" "SIGTERM" && [ ! -e "$L/after-read.txt" ] && [ ! -e "$L/preflight-after.txt" ]' "no SIGTERM was sent; no direct read and no second preflight"
check '! has "$D/stuck.mock.log" "BUS MASTER ON" && [ "$(conns stuck)" = 1 ]' "the upstream was never closed: no session ended with bus mastering on, no other session"
check 'has "$L/icudad.log" "WEDGED: clear: \|WEDGED: PCI_COMMAND read\|bit 2 still set"' "icudad says why it is WEDGED"
pkill -KILL -f "icudad --card --listen /tmp/icuda-card\..* --upstream $D/stuck/tinygpu.sock"

echo "4: the client ends by itself before the trigger: no kill sent, INCONCLUSIVE, icudad still clears and stops"
start_mock exit
run_script exit KC_FAKE_MODE=exit-early -- --owner-present
rc=$?
L=$(logdir exit)
check '[ $rc = 2 ] && has "$D/exit.out" "VERDICT: INCONCLUSIVE (the client ended by itself before the kill; icudad still cleared): rerun"' "exit 2, INCONCLUSIVE, rerun (got $rc)"
check 'has "$D/exit.out" "kill reached a live client:              no" && ! has "$D/exit.out" "SIGKILL sent"' "no kill was sent"
check 'has "$L/icudad.log" "teardown of client 2 done" && has "$L/icudad.log" "SIGTERM: bus master off and read back" && [ "$(icudads exit)" = 0 ]' "icudad cleared, stopped and exited"

echo "5: refusals: nothing connects to the server"
start_mock ref
run_script ref ICUDAD_REAL_CARD_OK= -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/ref.out" "refusing: ICUDAD_REAL_CARD_OK=1"' "no ICUDAD_REAL_CARD_OK: refused (rc $rc)"
run_script ref ICUDAD_REAL_CARD_OK=yes -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/ref.out" "refusing: ICUDAD_REAL_CARD_OK=1"' "ICUDAD_REAL_CARD_OK=yes: refused (rc $rc)"
run_script ref ICUDAD_REAL_READONLY_OK= -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/ref.out" "refusing: ICUDAD_REAL_READONLY_OK=1"' "no ICUDAD_REAL_READONLY_OK: refused (rc $rc)"
run_script ref -- ; rc=$?
check '[ $rc = 1 ] && has "$D/ref.out" "only with the owner present"' "no --owner-present: refused (rc $rc)"
check '[ "$(conns ref)" = 0 ] && [ ! -e "$D/ref/pf.count" ]' "none of them ran preflight or connected"
make_preflight pfabort abort
start_mock pfabort
run_script pfabort -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/pfabort.out" "preflight did not say VERDICT: OK" && [ "$(conns pfabort)" = 0 ] && [ "$(icudads pfabort)" = 0 ]' \
  "preflight ABORT: stopped before icudad, nothing connected (rc $rc)"
start_mock busy
perl -MIO::Socket::UNIX -e '$s = IO::Socket::UNIX->new(Peer => $ARGV[0]) or die; sleep 30' "$D/busy/tinygpu.sock" &
PIDS+=($!); HOLDER=$!
for _ in $(seq 1 200); do [ "$(conns busy)" = 1 ] && break; sleep 0.01; done
run_script busy -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/busy.out" "a client is being served" && [ "$(conns busy)" = 1 ] && [ "$(icudads busy)" = 0 ]' \
  "another client on the server (lsof: two descriptors): stopped, no icudad (rc $rc)"
kill -KILL $HOLDER 2>/dev/null
start_mock gpu
perl -e 'sleep 30' -- "kc-fake-gpu-gpu-$$" &
PIDS+=($!); GPUP=$!
sleep 0.1
run_script gpu -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/gpu.out" "a GPU process is running" && [ "$(conns gpu)" = 0 ]' "a GPU process running: stopped, nothing connected (rc $rc)"
kill -KILL $GPUP 2>/dev/null
REALTMP=$(getconf DARWIN_USER_TEMP_DIR)
knobs_ok=1
# These use the real socket pathname only as input to --dry-run.
for mode in default --no-kill --run-bench --kill-icudad --record-boot; do
  mode_args=()
  [ "$mode" = default ] || mode_args=("$mode")
  for knob in KC_FAKE_CLIENT KC_TEST_FW_DIR KC_TEST_MODEL; do
    env -u MACUDA -u ICUDA_BUILD TMPDIR="$REALTMP" "$knob=$D/stub" KC_LOGROOT="$D/realknob" \
      bash "$SCRIPT" --dry-run ${mode_args[@]+"${mode_args[@]}"} >"$D/realknob.out" 2>&1; rc=$?
    [ "$rc" = 1 ] && has "$D/realknob.out" "refusing: test-only override(s) $knob=" || knobs_ok=0
  done
  case "$mode" in
    --record-boot) own_client="$HERE/build/bootrec" ;;
    --run-bench) own_client="$HERE/build/first-model/sm_86/bin/llama-bench" ;;
    *) own_client="$HERE/build/first-model/sm_86/bin/llama-simple" ;;
  esac
  env -u MACUDA -u ICUDA_BUILD -u KC_BIN TMPDIR="$REALTMP" KC_LOGROOT="$D/realknob" \
    KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$SCRIPT" --dry-run \
    ${mode_args[@]+"${mode_args[@]}"} >"$D/real-mode.out" 2>&1; rc=$?
  check '[ "$rc" = 0 ] && grep -Fq "client          $own_client" "$D/real-mode.out" &&
    grep -F "TINYNV_SOCKET=" "$D/real-mode.out" | grep -F "$own_client " | grep -Fq "client.out" &&
    [ ! -e "$D/realknob" ]' "real-socket dry-run $mode plans the own-client command without starting it"
done
for knob in MB_TEST_MODEL MB_TEST_GIT_REPO; do
  env -u MACUDA TMPDIR="$REALTMP" "$knob=$D/stub" bash "$HERE/test/card/macuda-bench.sh" --dry-run >"$D/realknob.out" 2>&1; rc=$?
  [ "$rc" = 1 ] && has "$D/realknob.out" "refusing: test-only override(s) $knob=" || knobs_ok=0
done
check '[ "$knobs_ok" = 1 ] && [ ! -e "$D/realknob" ]' "each test-only fixture knob is refused on the real socket before anything"
env -u ICUDA_BUILD -u KC_TEST_MODEL TMPDIR="$REALTMP" MACUDA=/nonexistent KC_MODEL="$D/absent-real-model" KC_LOGROOT="$D/realknob" bash "$SCRIPT" --dry-run --run-model >"$D/realmac.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/realmac.out" "REFUSED: explicit KC_MODEL is missing" && has "$D/realmac.out" "$HERE/tools/preflight.sh" && has "$D/realmac.out" "icuda-bmclear --sock" && [ ! -e "$D/realknob" ]' "an alternate MACUDA on a real-socket dry run prints the plan and refuses an explicit missing model"
env -u MB_TEST_MODEL TMPDIR="$REALTMP" MACUDA=/nonexistent MB_MODEL="$D/absent-real-model" bash "$HERE/test/card/macuda-bench.sh" --dry-run >"$D/realmb.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/realmb.out" "run bash .*toolchain/fetch-model.sh" && has "$D/realmb.out" "$HERE/tools/preflight.sh"' "the baseline dry run also prints the in-tree preflight and model-fetch instruction"
env -u MACUDA TMPDIR="$REALTMP" ICUDA_BUILD="$D" KC_LOGROOT="$D/realknob" bash "$SCRIPT" --dry-run >"$D/realbld.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/realbld.out" "refusing: test-only override(s) ICUDA_BUILD=$D"' "ICUDA_BUILD elsewhere with the real socket: refused (rc $rc)"

echo "6: a DART fault in the preflight afterwards: FAIL"
make_preflight dart ok-then-abort
start_mock dart
run_script dart KC_FAKE_MODE=dma -- --owner-present; rc=$?
check '[ $rc = 1 ] && has "$D/dart.out" "VERDICT: FAIL (preflight afterwards did not say VERDICT: OK)" && has "$D/dart.out" "DART ERROR DATA PRESENT"' "FAIL on the DART line (rc $rc)"
check '[ "$(icudads dart)" = 0 ] && has "$(logdir dart)/icudad.log" "SIGTERM: bus master off"' "icudad was still stopped cleanly first"

echo "7: the server's pid set changes during the run: FAIL"
start_mock pid
( run_script pid KC_FAKE_MODE=dma KC_KILL_MIN_MS=1500 KC_KILL_MAX_MS=1500 -- --owner-present; echo $? > "$D/pid.rc" ) &
SUB=$!
for _ in $(seq 1 1000); do grep -q "client pid" "$D/pid.out" 2>/dev/null && break; sleep 0.01; done
perl -e 'sleep 30' -- "mock_tg --listen $D/pid/tinygpu.sock" &
PIDS+=($!)
wait $SUB
rc=$(cat "$D/pid.rc")
check '[ "$rc" = 1 ] && has "$D/pid.out" "the TinyGPU server.s pid changed" && has "$D/pid.out" "unchanged: no"' "FAIL when another process appears as the server (rc $rc)"

echo "8: --dry-run prints the plan and starts nothing"
start_mock dry
run_script dry -- --dry-run; rc=$?
check '[ $rc = 0 ] && has "$D/dry.out" "kill -KILL <client pid>" && has "$D/dry.out" "--card --listen /tmp/icuda-card.XXXXXX/icudad.sock --upstream $D/dry/tinygpu.sock"' "the plan names every step (rc $rc)"
mkdir -p "$D/ownbuild/first-model/sm_86/bin"
: > "$D/ownbuild/first-model/sm_86/bin/llama-simple"
chmod +x "$D/ownbuild/first-model/sm_86/bin/llama-simple"
env TMPDIR="$D/dry/" ICUDA_BUILD="$D/ownbuild" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" \
  bash "$SCRIPT" --dry-run >"$D/own-default.out" 2>&1
check 'has "$D/own-default.out" "client          $D/ownbuild/first-model/sm_86/bin/llama-simple" && ! has "$D/own-default.out" "pick-bin.sh"' \
  "the default stage-2 client is iCuda's own llama-simple"
check 'has "$D/dry.out" "TINYNV_EMERGENCY_BM=0 TINYNV_WATCHDOG=0 TINYNV_BMCLEAR_HELPER=" && has "$D/dry.out" "TEST OVERRIDES"' "the client's switches and the overrides are shown"
check '[ "$(conns dry)" = 0 ] && [ ! -e "$D/dry/logs" ] && [ ! -e "$D/dry/pf.count" ] && [ "$(icudads dry)" = 0 ]' "nothing ran: no connection, no preflight, no log directory, no icudad"
check 'has "$D/dry.out" "stage 1:  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 .*kill-client.sh --owner-present --no-kill" && has "$D/dry.out" "stage 2:  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 .*kill-client.sh --owner-present$"' \
  "the plan shows both stages"
check 'has "$D/dry.out" "launched DETACHED\|each launched DETACHED" && has "$D/dry.out" "KC_DETACHED=1 KC_RUN_DIR=<run dir> perl -MPOSIX" && has "$D/dry.out" "--foreground < /dev/null >> <run dir>/run.log 2>&1" && has "$D/dry.out" "until\|while \[ ! -f"' \
  "the plan shows the detached launch and the watch command"
check 'has "$D/dry.out" "lsof -a -U -p <client pid>" && has "$D/dry.out" "(c) the server holds" && has "$D/dry.out" "TINYGPU_APP=/nonexistent/icuda-card-test/TinyGPU"' \
  "the plan shows the pairing checks and the TINYGPU_APP override"
check 'grep "robench $D/dry/tinygpu.sock 1 1" "$D/dry.out" | grep -q "IGNORE"' "the direct read is shown, under the wrapper that ignores INT, TERM and HUP"
env -u ICUDA_BUILD -u MACUDA TMPDIR="$REALTMP" KC_LOGROOT="$D/dry-real" bash "$SCRIPT" --dry-run --foreground >"$D/dry-fg.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/dry-fg.out" "refusing: --foreground with the real server.s socket" && [ ! -e "$D/dry-real" ]' "--foreground with the real socket: refused (rc $rc)"
# A fake build root exercises the missing artifact while the printed command still points at this complete repo.
mkdir -p "$D/no-own"
TMPDIR="$D/dry/" ICUDA_BUILD="$D/no-own" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$SCRIPT" --dry-run >"$D/dry-real.out" 2>&1; rc=$?
check '[ $rc = 0 ] && has "$D/dry-real.out" "first-model/sm_86/bin/llama-simple.*MISSING" && ! has "$D/dry-real.out" "pick-bin.sh"' \
  "a missing own client is reported but the complete dry-run plan succeeds (rc $rc)"
pipeline_cmd=$(sed -n 's/^  pipeline command: //p' "$D/dry-real.out" | head -1)
( cd "$HERE" && eval "$pipeline_cmd --dry-run cubins" ) >"$D/hint-run.out" 2>&1; hint_rc=$?
check '[ -n "$pipeline_cmd" ] && [ "$hint_rc" = 0 ] && has "$D/dry-real.out" "toolchain/fetch-cuda-headers.sh; bash .*toolchain/build-cubins.sh --install; bash .*toolchain/fetch-llama.sh"' "the printed absolute pipeline command works from the repo root with --dry-run (rc $hint_rc)"

mkdir -p "$AUTODEST/missing-default"
env TMPDIR="$D/dry/" ICUDA_BUILD="$B" KC_TEST_MODEL_DEST="$AUTODEST/missing-default" bash "$SCRIPT" --dry-run >"$D/missing-default.out" 2>&1; rc=$?
check '[ $rc = 0 ] && has "$D/missing-default.out" "missing: the real run downloads it with: bash .*toolchain/fetch-model.sh"' \
  "a missing pinned default is downloadable and does not fail dry-run (rc $rc)"
env TMPDIR="$D/dry/" ICUDA_BUILD="$B" KC_MODEL="$D/does-not-exist.gguf" bash "$SCRIPT" --dry-run >"$D/missing-explicit.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/missing-explicit.out" "REFUSED: explicit KC_MODEL is missing"' "a missing explicit KC_MODEL remains refused (rc $rc)"

printf 'offline model fixture\n' > "$D/model-source"
MSHA=$(shasum -a 256 "$D/model-source" | cut -d' ' -f1); MSIZE=$(wc -c < "$D/model-source" | tr -d ' ')
mkdir -p "$AUTODEST/auto-model"
start_mock autodl
run_script autodl LC_ALL=en_US.UTF-8 KC_TEST_MODEL_DEST="$AUTODEST/auto-model" ICUDA_TEST_MODEL_URL="file://$D/model-source" ICUDA_TEST_MODEL_SHA256="$MSHA" ICUDA_TEST_MODEL_SIZE="$MSIZE" KC_FAKE_MODE=finish -- --owner-present --no-kill; rc=$?
check '[ $rc = 0 ] && has "$D/autodl.out" "VERDICT: PASS" && cmp "$D/model-source" "$AUTODEST/auto-model/qwen2.5-0.5b-instruct-q8_0.gguf"' \
  "a real mock run auto-fetches the pinned default from the offline test URL (rc $rc)"
check 'has "$(logdir autodl)/client.err" "env LC_ALL=en_US.UTF-8"' "the client inherits the caller locale"
mkdir -p "$AUTODEST/bad-model"; printf bad > "$AUTODEST/bad-model/qwen2.5-0.5b-instruct-q8_0.gguf"
run_script dry KC_TEST_MODEL_DEST="$AUTODEST/bad-model" ICUDA_TEST_MODEL_URL="file://$D/model-source" ICUDA_TEST_MODEL_SHA256="$MSHA" ICUDA_TEST_MODEL_SIZE="$MSIZE" -- --owner-present; rc=$?
cp "$D/dry.out" "$D/bad-model.out"
check '[ $rc = 1 ] && has "$D/bad-model.out" "exists but does not match.*move it away"' "a bad pinned default fails closed before the card path (rc $rc)"

mkdir -p "$D/no-getconf"
printf '#!/bin/sh\nexit 1\n' > "$D/no-getconf/getconf"; chmod +x "$D/no-getconf/getconf"
PATH="$D/no-getconf:$PATH" TMPDIR="$D/dry/" bash "$SCRIPT" --dry-run >"$D/no-getconf.out" 2>&1; rc=$?
check '[ "$rc" = 1 ] && has "$D/no-getconf.out" "cannot determine the real Darwin temp directory"' "getconf failure is a hard refusal, never a fake-socket classification"

echo "9: the kernel log reader on (log stream and log show only read the system log): PASS, 0 fault lines"
start_mock klog
run_script klog KC_KERNLOG=1 KC_FAKE_MODE=dma -- --owner-present; rc=$?
L=$(logdir klog)
check '[ $rc = 0 ] && has "$D/klog.out" "VERDICT: PASS" && has "$D/klog.out" "kernel DART fault lines over the run: 0"' "PASS with the kernel log read, no fault line (rc $rc)"
check 'has "$L/kern-stream.log" "Filtering the log data" && [ -s "$L/kern-show.log" ] && has "$D/klog.out" "0 in the stream, 0 in log show since "' \
  "the stream wrote its header, log show read the same span"
KR=$(sed -n 's/.*kernel log reader pid \([0-9]*\) .*/\1/p' "$D/klog.out" | head -1)
check '[ -n "$KR" ] && ! kill -0 $KR 2>/dev/null' "the kernel log reader (pid $KR) is not left running"

echo "10: this script interrupted (SIGTERM) during the kill delay: nothing signalled, operator steps, exit 130"
start_mock intr
RUN_BG=1 run_script intr KC_FAKE_MODE=dma KC_KILL_MIN_MS=4000 KC_KILL_MAX_MS=4000 -- --owner-present
for _ in $(seq 1 1000); do grep -q "the kill comes in" "$D/intr.out" 2>/dev/null && break; sleep 0.01; done
kill -TERM $SPID
wait $SPID; rc=$?
IC=$(sed -n 's/.*kill-client: client pid \([0-9]*\)$/\1/p' "$D/intr.out" | head -1)
check '[ $rc = 130 ] && has "$D/intr.out" "interrupted (SIGTERM): nothing was signalled" && has "$D/intr.out" "==== OPERATOR STEPS"' "exit 130, says so, prints the operator steps (rc $rc)"
check '[ "$(icudads intr)" = 1 ] && [ -n "$IC" ] && kill -0 $IC 2>/dev/null' "icudad and the client (pid $IC) are both still running"
check '! has "$D/intr.out" "SIGKILL sent" && ! has "$(logdir intr)/icudad.log" "client 2 gone"' "no kill was sent; icudad still serves the client"
[ -n "$IC" ] && kill -KILL $IC 2>/dev/null
pkill -KILL -f "icudad --card --listen /tmp/icuda-card\..* --upstream $D/intr/tinygpu.sock"

# a stopped run, cleaned up by the test: its client and icudad, found by the case's socket
stop_case() {
  local c; c=$(sed -n 's/.*kill-client: client pid \([0-9]*\)$/\1/p' "$D/$1.out" | head -1)
  [ -n "$c" ] && kill -KILL "$c" 2>/dev/null
  pkill -KILL -f "icudad --card --listen /tmp/icuda-card\..* --upstream $D/$1/tinygpu.sock"
}
for pc in "11 pa a dma-pair" "12 pb b dma-server" "13 pc c dma"; do
  read -r PN PC PL PM <<< "$pc"
  echo "$PN: pairing check ($PL) not met before the kill: halted, no kill sent, icudad and the client left as they are"
  if [ "$PL" = c ]; then start_mock $PC MOCK_TG_EXTRA_FD_AT=1; else start_mock $PC; fi
  run_script $PC KC_FAKE_MODE=$PM CARD_FAKE_SERVER="$D/$PC/tinygpu.sock" -- --owner-present; rc=$?
  check '[ $rc = 1 ] && has "$D/$PC.out" "STOPPED: a gate before the kill is not met: .*($PL) " && has "$D/$PC.out" "No kill sent"' "exit 1, stopped on ($PL) (rc $rc)"
  check '! has "$D/$PC.out" "SIGKILL sent" && ! has "$(logdir $PC)/icudad.log" "client 2 gone" && [ "$(icudads $PC)" = 1 ]' "nothing signalled: icudad still serves the client"
  check 'has "$D/$PC.out" "==== OPERATOR STEPS" && has "$D/$PC.out" "the client is still running. To go on by hand: kill -KILL"' "the operator steps are printed"
  stop_case $PC
done
check '! has "$D/pc.out" "(a) " && ! has "$D/pc.out" "(b) " && has "$D/pc.out" "(c) the server holds $D/pc/tinygpu.sock on 3 descriptor"' "(c) alone failed with an extra server descriptor"
check '! has "$D/pa.out" "(b) " && has "$D/pa.out" "(a) the client has 3 unix socket"' "(a) alone failed with a socketpair"

echo "13b: the client also holds a socket into a datagram receiver others are connected to (as /var/run/syslog): left out, PASS"
start_mock sl
perl -MSocket -e 'socket(my $s, AF_UNIX, SOCK_DGRAM, 0) or die; bind($s, pack_sockaddr_un($ARGV[0])) or die "bind: $!"; sleep 60' "$D/sl/sink.sock" &
PIDS+=($!)
for _ in $(seq 1 300); do [ -S "$D/sl/sink.sock" ] && break; sleep 0.01; done
perl -MSocket -e 'socket(my $s, AF_UNIX, SOCK_DGRAM, 0) or die; connect($s, pack_sockaddr_un($ARGV[0])) or die "connect: $!"; sleep 60' "$D/sl/sink.sock" &
PIDS+=($!)
sleep 0.2
run_script sl KC_FAKE_MODE=dma-sink CARD_FAKE_SINK="$D/sl/sink.sock" -- --owner-present; rc=$?
check '[ $rc = 0 ] && has "$D/sl.out" "VERDICT: PASS" && has "$D/sl.out" "gates before the kill: all met"' "exit 0, PASS (rc $rc)"
check 'has "$(logdir sl)/client.err" "also connected straight to $D/sl/sink.sock" && grep -q "lsof: 0x[0-9a-f]* ->0x[0-9a-f]*: a shared sink (a datagram receiver such as the system log), not a connection; left out" "$D/sl.out"' \
  "the client held the sink socket, and the log names it as left out"

echo "14: icudad SIGKILLed during the kill delay: halted; the steps say icudad is GONE and give the one-shot clear"
start_mock idie
RUN_BG=1 run_script idie KC_FAKE_MODE=dma KC_KILL_MIN_MS=3000 KC_KILL_MAX_MS=3000 -- --owner-present
for _ in $(seq 1 1000); do grep -q "the kill comes in" "$D/idie.out" 2>/dev/null && break; sleep 0.01; done
IP=$(sed -n 's/.*kill-client: icudad pid \([0-9]*\)$/\1/p' "$D/idie.out" | head -1)
[ -n "$IP" ] && kill -KILL "$IP"
wait $SPID; rc=$?
check '[ $rc = 1 ] && [ -n "$IP" ] && has "$D/idie.out" "STOPPED: icudad (pid $IP) .*\(died while serving the client; the client died with it\|is gone before the kill\)"' \
  "exit 1, stopped because icudad (pid $IP) is gone (rc $rc)"
check 'has "$D/idie.out" "icudad (pid $IP) is GONE" && has "$D/idie.out" "Run the one-shot bus-master clear on the server.s socket NOW:" && grep -qFx "   ICUDA_BMCLEAR_REAL_OK=1 $B/icuda-bmclear --sock $D/idie/tinygpu.sock" "$D/idie.out"' \
  "the steps give the one-shot clear on the server's socket, with the exact command"
check '! has "$D/idie.out" "Leave icudad running" && ! has "$D/idie.out" "kill -TERM $IP" && ! has "$D/idie.out" "kill -KILL $IP" && ! has "$D/idie.out" "ended by itself"' \
  "no 'leave icudad running', no kill of the dead pid, no 'ended by itself'"
check '! has "$D/idie.out" "SIGKILL sent" && has "$(logdir idie)/DONE" "exit=1"' "no kill sent; DONE written"
stop_case idie

echo "15: stage 1 (--no-kill): iCuda's own client with scrubbed environment, the client runs to its end: PASS"
start_mock nk
run_script nk KC_FAKE_MODE=finish TINYNV_WATCHDOG=0 TINYNV_EMERGENCY_BM=0 TINYNV_BMCLEAR_HELPER=/x -- --owner-present --no-kill; rc=$?
L=$(logdir nk)
check '[ $rc = 0 ] && has "$D/nk.out" "VERDICT: PASS (stage 1: .*pairing for stage 2 would hold: yes)"' "exit 0, PASS, the pairing would hold (rc $rc)"
check 'has "$L/client.err" "env TINYNV_SOCKET=" && has "$L/client.err" "env TINYGPU_APP=/nonexistent/" && ! has "$L/client.err" "env TINYNV_WATCHDOG\|env TINYNV_EMERGENCY_BM\|env TINYNV_BMCLEAR_HELPER"' \
  "the client had icudad's socket and none of the three switches, though the caller set them"
check 'has "$D/nk.out" "the client ended by itself after" && has "$D/nk.out" "client exit status 0" && ! has "$D/nk.out" "SIGKILL sent"' "no kill; the client exited 0"
check 'has "$D/nk.out" "bus-master-on write by the client:       yes" && has "$L/icudad.log" "teardown of client 2 done" && has "$L/icudad.log" "SIGTERM: bus master off and read back"' \
  "the client turned bus mastering on; icudad cleared after it and on the stop"
check 'has "$L/after-read.txt" "pci_command_before=0x0002" && [ "$(icudads nk)" = 0 ] && has "$L/DONE" "exit=0"' "bit 2 clear afterwards; no icudad left; DONE"
check '[ "$(basename "$L")" != "${L%-nokill}" ]' "the run directory is marked -nokill"

echo "16: stage 1 with a client that never turns bus mastering on: INCONCLUSIVE, rerun"
start_mock nkb
run_script nkb KC_FAKE_MODE=finish-nobm -- --owner-present --no-kill; rc=$?
check '[ $rc = 2 ] && has "$D/nkb.out" "VERDICT: INCONCLUSIVE (stage 1: the client never turned bus mastering on through icudad: the card was not used): rerun"' "exit 2 (rc $rc)"

echo "17: the detached launch: returns at once; killing the launching shell's process group and its parent leaves the run going"
start_mock det
make_preflight det ok
# the environment exported, not in argv: the launcher's own command line must not carry the GPU-process pattern
# a parent shell and the launching shell in one new process group: the parent waits on the launcher, which runs the
# script and then lingers, as a tool's shell would
( export TMPDIR="$D/det/" ICUDA_BUILD="$B" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" KC_LOGROOT="$D/det/logs" KC_PREFLIGHT="$D/det/preflight.sh" \
    KC_SERVER_PGREP="mock_tg --listen $D/det/tinygpu.sock" KC_GPU_PGREP="kc-fake-gpu-det-$$" KC_FAKE_CLIENT="$B/card_fakeclient" \
    KC_TEST_FW_DIR="$D/fw" KC_KERNLOG=0 KC_TRIGGER_BYTES=300 KC_KILL_MIN_MS=3000 KC_KILL_MAX_MS=3000 KC_FAKE_MODE=dma \
    ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1
  exec perl -MPOSIX -e 'POSIX::setsid(); exec @ARGV' sh -c "echo \$\$ > $D/det.pgid; sh -c 'bash $SCRIPT --owner-present > $D/det.out 2>&1; echo launched >> $D/det.out; sleep 60' & wait" ) &
PIDS+=($!)
for _ in $(seq 1 1000); do grep -q "^launched" "$D/det.out" 2>/dev/null && break; sleep 0.01; done
check 'has "$D/det.out" "running DETACHED, pid [0-9]*" && has "$D/det.out" "pid file       $D/det/logs/card-fault-.*/run.pid" && has "$D/det.out" "watch:  " && has "$D/det.out" "^launched"' \
  "the launch returned with the run directory, the pid file and the watch command"
L=$(logdir det)
RP=$(cat "$L/run.pid" 2>/dev/null)
for _ in $(seq 1 1000); do grep -q "the kill comes in" "$L/run.log" 2>/dev/null && break; sleep 0.01; done
PG=$(cat "$D/det.pgid")
check '[ -n "$RP" ] && [ "$(ps -o pgid= -p "$RP" | tr -d " ")" != "$PG" ] && has "$L/run.log" "the kill comes in"' "the run (pid $RP) is in a process group of its own and is in its kill delay"
kill -KILL -- -"$PG"
wait "$PG" 2>/dev/null   # the parent shell is this script's child: reaped, or kill -0 would still find its zombie
sleep 0.2
check '! kill -0 "$PG" 2>/dev/null && kill -0 "$RP" 2>/dev/null' "the launcher's group and its parent are gone; the run lives"
WATCH=$(sed -n 's/^  watch: *//p' "$D/det.out")
timeout_s=60; ( eval "$WATCH" ) > "$D/det.watch" 2>&1 & WP=$!
for _ in $(seq 1 $((timeout_s * 10))); do kill -0 $WP 2>/dev/null || break; sleep 0.1; done
kill $WP 2>/dev/null
check 'has "$L/DONE" "exit=0" && has "$L/DONE" "VERDICT: PASS" && has "$D/det.watch" "VERDICT: PASS" && has "$D/det.watch" "exit=0"' "the run finished and PASSed; the watch command printed DONE and the log"
check 'has "$L/run.log" "SIGKILL sent to the client" && has "$L/icudad.log" "SIGTERM: bus master off and read back; closing the upstream and exiting 0" && [ "$(icudads det)" = 0 ]' \
  "the kill, the teardown and the stop all happened after the launcher was killed"

echo "18: the direct read's wrapper ignores INT, TERM and HUP (robench installs no handler of its own for them)"
eval "$(grep '^NOSIG=' "$SCRIPT")"
OUT=$("${NOSIG[@]}" sh -c 'kill -INT $$; kill -TERM $$; kill -HUP $$; echo survived' 2>&1)
check '[ "$OUT" = survived ] && ! grep -Eq "SIG(INT|TERM|HUP)" "$HERE/bench/robench.c"' "a signal cannot cut the direct read short ($OUT)"

echo "19: the detached child refusing before its run's traps (emulated: KC_DETACHED=1 KC_RUN_DIR): run.pid and DONE with the reason"
mkdir -p "$D/early1" "$D/early2"
env TMPDIR="$D/early/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" KC_DETACHED=1 KC_RUN_DIR="$D/early1" KC_KILL_MIN_MS=abc bash "$SCRIPT" --owner-present --foreground >"$D/early1.out" 2>&1 & EP=$!
wait $EP; rc=$?
check '[ $rc = 1 ] && [ "$(cat "$D/early1/run.pid" 2>/dev/null)" = "$EP" ] && has "$D/early1/DONE" "exit=1" && has "$D/early1/DONE" "VERDICT: REFUSED (KILL_MIN must be a whole number (got .abc.))"' \
  "a knob refused at the top: run.pid is the child's pid, DONE says exit 1 and why (rc $rc)"
env -u ICUDAD_REAL_CARD_OK TMPDIR="$D/early/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" KC_DETACHED=1 KC_RUN_DIR="$D/early2" ICUDA_BUILD="$B" KC_FAKE_CLIENT="$B/card_fakeclient" bash "$SCRIPT" --owner-present --foreground >"$D/early2.out" 2>&1; rc=$?
check '[ $rc = 1 ] && [ -s "$D/early2/run.pid" ] && has "$D/early2/DONE" "VERDICT: REFUSED (refusing: ICUDAD_REAL_CARD_OK=1"' "the opt-in missing in the child: DONE says so (rc $rc)"

echo "20: the watch command: no run.pid ever, a dead pid without DONE, a pid that comes late and then DONE"
eval "$(grep '^watch_cmd()' "$SCRIPT")"
mkdir -p "$D/w1" "$D/w2" "$D/w3"
( eval "$(watch_cmd "$D/w1" 2)" ) > "$D/w1.out" 2>&1
check 'has "$D/w1.out" "NO RUN PID: the detached run wrote no run.pid in 2 s" && ! has "$D/w1.out" "RUN DIED"' "no run.pid: says so, not that the run died"
sh -c 'exit 0' & DP=$!; wait $DP; echo $DP > "$D/w2/run.pid"
( eval "$(watch_cmd "$D/w2" 2)" ) > "$D/w2.out" 2>&1
check 'has "$D/w2.out" "THE RUN DIED WITHOUT DONE"' "a dead pid and no DONE: the run died"
( sleep 1; sh -c 'echo $$ > "$1/run.pid"; sleep 2; printf "exit=0\nVERDICT: PASS (late)\n" > "$1/DONE"' sh "$D/w3" ) &
( eval "$(watch_cmd "$D/w3" 10)" ) > "$D/w3.out" 2>&1
check 'has "$D/w3.out" "VERDICT: PASS (late)" && ! has "$D/w3.out" "RUN DIED" && ! has "$D/w3.out" "NO RUN PID"' "a pid that appears late, then DONE: DONE is printed"

echo "21: --run-model (the first model): a stand-in for iCuda's llama-simple; PASS only for every token, this build, on the card"
# fake-llama MODE: with no TINYNV_SOCKET, the CPU reference's lines (exit 0); with one, the lines iCuda's llama-simple
# prints around card_fakeclient (which opens the session, turns bus mastering on and off, exits 0). gpu is the run that
# must PASS; every other mode changes one thing that must not (the verifier's false PASSes among them).
EXPECT="icuda $(git -C "$HERE" describe --always --dirty --abbrev=12)"
FL="$D/fake-llama.sh"
cat > "$FL" <<EOF
#!/bin/bash
m=\$1
env | grep -E '^(TINYNV_|ICUDA_|ICUDAD_)' | sed 's/^/fake-llama: env /' >&2
if [ -z "\${TINYNV_SOCKET:-}" ]; then
  echo "[icudart] no GPU: the driver opened its null device (no TINYNV_SOCKET), which computes nothing; reporting no CUDA device." >&2
  echo "ggml_cuda_init: failed to initialize CUDA: no CUDA-capable device is detected" >&2
  echo "The capital of France is Paris. (cpu)"; echo "main: decoded 32 tokens in 0.50 s, speed: 64.00 t/s" >&2; exit 0
fi
build="[icudart] libicuda build $EXPECT"; dev="  Device 0: GA106 (sm_86), compute capability 8.6, VMM: no, VRAM: 12288 MiB"
off=25/25 ntok=32 runs=31 perf=1 bm=finish
case \$m in
cpu)       echo "[icudart] no GPU: tinynv_init failed" >&2; echo "ggml_cuda_init: failed to initialize CUDA: no CUDA-capable device is detected" >&2; dev=; off=0/25 ;;
nobm)      bm=finish-nobm ;;
partial)   ntok=1 runs=0 ;;              # one token of 32, its own accounting consistent
shortperf) runs=7 ;;                     # 32 claimed, llama.cpp's eval runs say otherwise
noperf)    perf=0 ;;
nobuild)   build= ;;                     # not linked on iCuda (macuda's binary, say)
oldbuild)  build="[icudart] libicuda build icuda 0123456789ab" ;;
otherdev)  dev="  Device 0: NVIDIA GeForce RTX 5090, compute capability 12.0, VMM: no, VRAM: 32607 MiB" ;;
sm120)     dev="  Device 0: GB202 (sm_120), compute capability 12.0, VMM: no, VRAM: 32607 MiB" ;;
nulldev)   dev="  Device 0: tinynv-null (no gpu), compute capability 12.0, VMM: no, VRAM: 32607 MiB" ;;
zerooff)   off=0/0 ;;
esac
[ -n "\$build" ] && echo "\$build" >&2
[ -n "\$dev" ] && echo "\$dev" >&2
echo "load_tensors: offloaded \$off layers to GPU" >&2
"$B/card_fakeclient" "\$bm" > /dev/null; rc=\$?
echo "The capital of France is Paris. (card)"; echo "main: decoded \$ntok tokens in 0.20 s, speed: 160.00 t/s" >&2
if [ "\$perf" = 1 ]; then
  echo "llama_perf_context_print: prompt eval time =       2.38 ms /     5 tokens (    0.48 ms per token,  2100.84 tokens per second)" >&2
  echo "llama_perf_context_print:        eval time =      30.00 ms /    \$runs runs   (    1.00 ms per token,  1000.00 tokens per second)" >&2
fi
exit \$rc
EOF
chmod +x "$FL"
start_mock rm
run_script rm KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=gpu ICUDA_RECORD="$D/rm-must-not-record" ICUDA_NULL_DEVICE=1 TINYNV_ARCH_CHECK=0 TINYNV_SKIP_UNLOAD_ON_DRAIN_FAIL=1 TINYNV_REASSERT_BME=0 ICUDA_TIMEOUT_MS=5 \
  -- --owner-present --run-model; rc=$?
L=$(logdir rm)
check '[ $rc = 0 ] && has "$D/rm.out" "VERDICT: PASS (first model: 32 tokens decoded on the card through icudad"' "run-model on the card: PASS (rc $rc; $D/rm.out)"
check 'case "$L" in *-model) true ;; *) false ;; esac && has "$L/cpu-ref.out" "Paris. (cpu)" && has "$D/rm.out" "text (CPU reference): *The capital of France is Paris. (cpu)" && has "$D/rm.out" "text (card): *The capital of France is Paris. (card)"' \
  "the CPU reference ran first, with no socket, and both texts are in the result ($L)"
check '[ "$(grep -c "^fake-llama: env " "$L/client.err")" = 2 ] && has "$L/client.err" "^fake-llama: env TINYNV_FW_DIR=$D/fw$" && has "$L/client.err" "^fake-llama: env TINYNV_SOCKET=/tmp/icuda-card\." && ! grep -q "^fake-llama: env " "$L/cpu-ref.err" && ! ls "$D"/rm-must-not-record.* > /dev/null 2>&1' \
  "the client's environment is scrubbed (the caller's TINYNV_ARCH_CHECK, TINYNV_REASSERT_BME, ICUDA_RECORD and other ICUDA_* gone; nothing recorded): TINYNV_FW_DIR and TINYNV_SOCKET only; the reference has none"
check 'has "$D/rm.out" "vendor_device 0x250410de: GA106" && has "$D/rm.out" "offload: *offloaded 25/25 layers to GPU; on the card: yes" && has "$D/rm.out" "build: *\[icudart\] libicuda build $EXPECT"' "the result names the card, build and offload"
# must-FAIL: each changes one thing (exit 1, the reason named; icudad still cleared)
for c in "cpu:CUDA did not initialize (llama.cpp ran on the CPU)" "partial:1 token(s) decoded of 32" "shortperf:eval runs 7" "noperf:eval runs none" \
         "nobuild:the client's build is 'none'" "oldbuild:not '$EXPECT'" "otherdev:the device is not the GA106 (sm_86) the probe read (Device 0: NVIDIA GeForce RTX 5090" \
         "sm120:the device is not the GA106 (sm_86)" "nulldev:the device is not the GA106 (sm_86) the probe read (Device 0: tinynv-null" "zerooff:not every layer offloaded (offloaded 0/0"; do
  m=${c%%:*} why=${c#*:}
  start_mock "rm-$m"
  run_script "rm-$m" KC_FAKE_CLIENT="$FL" KC_FAKE_MODE="$m" -- --owner-present --run-model; rc=$?
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/rm-$m.out" | grep -qF -- "$why" && has "$D/rm-$m.out" "clear on the stop verified: yes"' "$m: FAIL naming '$why', icudad still cleared (rc $rc; $D/rm-$m.out)"
done
start_mock rmn
run_script rmn KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=nobm -- --owner-present --run-model; rc=$?
check '[ $rc = 2 ] && has "$D/rmn.out" "VERDICT: INCONCLUSIVE (stage 1: the client never turned bus mastering on"' "no bus-master write: INCONCLUSIVE (rc $rc)"
start_mock rmc MOCK_TG_VENDOR_DEVICE=0x2b8510de
run_script rmc KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=gpu -- --owner-present --run-model; rc=$?
check '[ $rc = 1 ] && has "$D/rmc.out" "kill-client: refusing: the card.s vendor_device is 0x2b8510de, not an sm_86 RTX 3060" && has "$(logdir rmc)/DONE" "VERDICT: REFUSED" && has "$(logdir rmc)/icudad.log" "SIGTERM: bus master off and read back" && ! has "$(logdir rmc)/icudad.log" "client 2 connected" && [ ! -e "$(logdir rmc)/client.err" ]' \
  "another card (a 5090's id): icudad stopped with a verified clear after the probe, no client started (rc $rc)"
start_mock rmf
run_script rmf KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=gpu KC_TEST_FW_DIR="$D/no-firmware" -- --owner-present --run-model; rf=$?
cp "$D/rmf.out" "$D/no-fw.out"
run_script rmf KC_FAKE_CLIENT="$FL" KC_TEST_MODEL="$D/no-model" -- --dry-run --run-model; dry_rm=$?
check '[ "$dry_rm" = 1 ] && has "$D/rmf.out" "REFUSED: .*KC_TEST_MODEL.*$D/no-model" && [ "$(conns rmf)" = 0 ]' "dry-run refuses an explicit missing test model before connecting"
run_script rmf KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=gpu KC_TEST_MODEL="$D/no-model" -- --owner-present --run-model; rm=$?
cp "$D/rmf.out" "$D/no-model.out"
run_script rmf KC_FAKE_CLIENT="$FL" KC_FAKE_MODE=gpu KC_PREFLIGHT="$D/no-preflight" -- --owner-present --run-model; rp=$?
check '[ $rf = 1 ] && has "$D/no-fw.out" "no GSP firmware at $D/no-firmware" && [ $rm = 1 ] && has "$D/no-model.out" "no model at $D/no-model" && [ $rp = 1 ] && has "$D/rmf.out" "no preflight at $D/no-preflight" && [ "$(conns rmf)" = 0 ]' "missing firmware, model and preflight: refused before anything connects"
# the binary checks (KC_BIN, no stand-in): a file with another build's id, and one with this build's id and sm_120 code
mkdir -p "$D/kb-old" "$D/kb-120" "$D/kb-ok"
{ echo "icuda 0123456789ab"; cat "$CUBIN_KERNELS/copy1d.sm_86.cubin"; } > "$D/kb-old/llama-simple"
{ echo "$EXPECT"; cat "$CUBIN_KERNELS/copy1d.sm_86.cubin" "$CUBIN_KERNELS/copy1d.sm_120.cubin"; } > "$D/kb-120/llama-simple"
chmod +x "$D/kb-old/llama-simple" "$D/kb-120/llama-simple"
for k in old 120; do
  start_mock "kb$k"
  run_script "kb$k" KC_FAKE_CLIENT= KC_BIN="$D/kb-$k" -- --owner-present --run-model; rc=$?
  check '[ $rc = 1 ] && [ "$(conns kb$k)" = 0 ]' "KC_BIN with $k: refused before anything connects (rc $rc)"
done
check 'has "$D/kbold.out" "carries build .icuda 0123456789ab., not this tree" && has "$D/kb120.out" "is not sm_86 code only (sm=86,120 images=2"' "the refusals name the build and the SMs"
env TMPDIR="$D/rmd/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$SCRIPT" --dry-run --run-model > "$D/rmd.out" 2>&1
check 'has "$D/rmd.out" "client          $HERE/build/first-model/sm_86/bin/llama-simple" && has "$D/rmd.out" "$HERE/build/first-model/sm_86/bin/llama-simple -m .*qwen2.5-0.5b-instruct-q8_0.gguf -ngl 99 -n 32 The.*capital"' \
  "--dry-run --run-model: iCuda's binary, the model, 32 tokens, the CPU reference"

# An unset model uses the pinned default; dry-run plans its download and a failed offline fetch stops before selection.
mkdir -p "$AUTODEST/rmd-unset"
env -u KC_TEST_MODEL -u KC_MODEL TMPDIR="$D/rmd/" MACUDA=/nonexistent KC_TEST_MODEL_DEST="$AUTODEST/rmd-unset" bash "$SCRIPT" --dry-run --run-model > "$D/model-unset.out" 2>&1; rc=$?
check '[ "$rc" = 0 ] && has "$D/model-unset.out" "missing: the real run downloads it with: bash .*fetch-model.sh" && has "$D/model-unset.out" "$HERE/tools/preflight.sh"' "run-model dry-run plans the unset pinned model download"
run_script dry KC_TEST_MODEL_DEST="$AUTODEST/rmd-unset" ICUDA_TEST_MODEL_URL="file://$D/no-such-model" -- --owner-present --no-kill; rc=$?
cp "$D/dry.out" "$D/model-unset-live.out"
run_script dry KC_FAKE_CLIENT= KC_BIN="$D/no-own" KC_TEST_MODEL_DEST="$AUTODEST/rmd-unset" ICUDA_TEST_MODEL_URL="file://$D/no-such-model" -- --owner-present --no-kill; missing_rc=$?
check '[ "$missing_rc" = 1 ] && has "$D/dry.out" "own client is missing" && ! has "$D/dry.out" "fetch-model.sh:"' "missing client stops before model fetch"
check '[ "$rc" = 1 ] && has "$D/model-unset-live.out" "pinned model fetch/verification failed" && ! has "$D/model-unset-live.out" "pick-bin"' "failed offline pinned fetch stops before client selection"
# An explicit missing KC_MODEL is never downloaded.
env -u KC_TEST_MODEL TMPDIR="$D/rmd/" MACUDA=/nonexistent KC_MODEL="$D/absent-model" bash "$SCRIPT" --dry-run --run-model > "$D/model-missing.out" 2>&1; rc=$?
check '[ "$rc" = 1 ] && has "$D/model-missing.out" "REFUSED: explicit KC_MODEL is missing" && has "$D/model-missing.out" "$HERE/tools/preflight.sh"' "run-model dry-run refuses an explicit missing model"
env -u KC_TEST_MODEL TMPDIR="$D/rmd/" MACUDA=/nonexistent KC_MODEL="$D/absent-model" bash "$SCRIPT" --owner-present --no-kill > "$D/model-missing-live.out" 2>&1; rc=$?
check '[ "$rc" = 1 ] && has "$D/model-missing-live.out" "explicit KC_MODEL is never downloaded" && ! has "$D/model-missing-live.out" "pick-bin"' "explicit missing model is refused before client selection"

echo "22: --run-bench: a stand-in for llama-bench; PASS only for this build, on the card, with a pp and a tg row"
# fake-bench MODE: what iCuda's llama-bench prints around card_fakeclient (which opens the session, turns bus mastering
# on and off, exits 0): the build and device lines on stderr, the markdown table on stdout (as the real binary printed
# it on the null device here). gpu must PASS; each other mode changes one thing that must not. mc is macuda's binary
# (its build line is libtinynv's), for --macuda-client.
FB="$D/fake-bench.sh"
cat > "$FB" <<EOF
#!/bin/bash
m=\${FB_MODE:-\$1}
env | grep -E '^(TINYNV_|ICUDA_|ICUDAD_|TINYCUDART_|TINYCUBLAS_|MACUDA_)' | sed 's/^/fake-bench: env /' >&2
build="[icudart] libicuda build $EXPECT"; dev="  Device 0: GA106 (sm_86), compute capability 8.6, VMM: no, VRAM: 12006 MiB"
pp="pp256 |    12113.35 ± 329.82" tg="tg128 |       282.40 ± 20.76" bm=finish rc=0
[ "\${FB_MC:-0}" = 1 ] && build="[tinycudart] libtinynv build 7d3177c"   # macuda's binary, for macuda-bench.sh
case \$m in
cpu)      echo "[icudart] no GPU: tinynv_init failed" >&2; echo "ggml_cuda_init: failed to initialize CUDA: no CUDA-capable device is detected" >&2; dev= ;;
notg)     tg= ;;
twopp)    tg="pp256 |    12000.00 ± 1.00" ;;   # two pp rows, no tg
nosd)     tg="tg128 |       282.40" ;;
oldbuild) build="[icudart] libicuda build icuda 0123456789ab" ;;
exit1)    rc=1 ;;
nobm)     bm=finish-nobm ;;
mc)       build="[tinycudart] libtinynv build 7d3177c" ;;
mcnone)   build= ;;
esac
[ -n "\$build" ] && echo "\$build" >&2
[ -n "\$dev" ] && { echo "ggml_cuda_init: found 1 CUDA devices (Total VRAM: 12006 MiB):" >&2; echo "\$dev" >&2; }
# straight on a fake ${TMPDIR}tinygpu.sock (macuda-bench.sh), the stand-in would refuse it as the real socket: give it
# another TMPDIR (the guard on the machine's own temp dir stays)
TMPDIR="$D/fb-tmp/" "$B/card_fakeclient" "\$bm" > /dev/null || exit \$?
echo "| model                          |       size |     params | backend    | ngl |            test |                  t/s |"
echo "| ------------------------------ | ---------: | ---------: | ---------- | --: | --------------: | -------------------: |"
echo "| qwen2 1B Q8_0                  | 638.74 MiB |   630.17 M | CUDA       |  99 |           \$pp |"
[ -n "\$tg" ] && echo "| qwen2 1B Q8_0                  | 638.74 MiB |   630.17 M | CUDA       |  99 |           \$tg |"
echo; echo "build: 401563f10 (12499)"
exit \$rc
EOF
chmod +x "$FB"
start_mock bn
run_script bn KC_FAKE_CLIENT="$FB" KC_FAKE_MODE=gpu TINYNV_ARCH_CHECK=0 TINYCUDART_TRACE=1 MACUDA_SPLIT_GRAPHS=1 ICUDA_TIMEOUT_MS=5 -- --owner-present --run-bench; rc=$?
L=$(logdir bn)
check '[ $rc = 0 ] && has "$D/bn.out" "VERDICT: PASS (bench, iCuda.s llama-bench ($EXPECT): pp256 12113.35 ± 329.82 t/s, tg128 282.40 ± 20.76 t/s on the card through icudad"' "run-bench on the card: PASS (rc $rc; $D/bn.out)"
check 'case "$L" in *-bench) true ;; *) false ;; esac && [ ! -e "$L/cpu-ref.out" ] && ! has "$D/bn.out" "lsof: client"' "no CPU reference and no pairing check (lsof) around the bench ($L)"
check 'has "$D/bn.out" "pp256 t/s (mean ± sd over 3): *12113.35 ± 329.82" && has "$D/bn.out" "tg128 t/s (mean ± sd over 3): *282.40 ± 20.76" && has "$D/bn.out" "device: *Device 0: GA106 (sm_86), compute capability 8.6, .*; on the card: yes"' \
  "the result prints pp and tg with their ±, and the device"
check '[ "$(grep -c "^fake-bench: env " "$L/client.err")" = 2 ] && has "$L/client.err" "^fake-bench: env TINYNV_FW_DIR=" && has "$L/client.err" "^fake-bench: env TINYNV_SOCKET=/tmp/icuda-card\."' \
  "the client's environment is scrubbed (TINYNV_ARCH_CHECK, TINYCUDART_TRACE, MACUDA_SPLIT_GRAPHS, ICUDA_*, ICUDAD_* gone)"
for c in "cpu:CUDA did not initialize (llama-bench ran on the CPU)" "notg:0 'tg128' row(s) in llama-bench's table, not 1" "twopp:2 'pp256' row(s)" \
         "nosd:the 'tg128' row's t/s is '282.40', not 'mean ± sd'" "oldbuild:not '$EXPECT'" "exit1:the client exited 1, not 0" "mc:the client's build is 'none'"; do
  m=${c%%:*} why=${c#*:}
  start_mock "bn-$m"
  run_script "bn-$m" KC_FAKE_CLIENT="$FB" KC_FAKE_MODE="$m" -- --owner-present --run-bench; rc=$?
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/bn-$m.out" | grep -qF -- "$why" && has "$D/bn-$m.out" "clear on the stop verified: yes"' "bench $m: FAIL naming '$why', icudad still cleared (rc $rc; $D/bn-$m.out)"
done
start_mock bnn
run_script bnn KC_FAKE_CLIENT="$FB" KC_FAKE_MODE=nobm -- --owner-present --run-bench; rc=$?
check '[ $rc = 2 ] && has "$D/bnn.out" "VERDICT: INCONCLUSIVE (stage 1: the client never turned bus mastering on"' "bench with no bus-master write: INCONCLUSIVE (rc $rc)"
start_mock bnc MOCK_TG_VENDOR_DEVICE=0x2b8510de
run_script bnc KC_FAKE_CLIENT="$FB" KC_FAKE_MODE=gpu -- --owner-present --run-bench; rc=$?
check '[ $rc = 1 ] && has "$D/bnc.out" "not an sm_86 RTX 3060" && ! has "$(logdir bnc)/icudad.log" "client 2 connected"' "bench on another card (a 5090's id): refused after the probe, no client (rc $rc)"
# a wrong build in the binary itself (KC_BIN, no stand-in): refused before anything connects
mkdir -p "$D/kbb"
{ echo "icuda 0123456789ab"; cat "$CUBIN_KERNELS/copy1d.sm_86.cubin"; } > "$D/kbb/llama-bench"; chmod +x "$D/kbb/llama-bench"
start_mock kbb
run_script kbb KC_FAKE_CLIENT= KC_BIN="$D/kbb" -- --owner-present --run-bench; rc=$?
check '[ $rc = 1 ] && [ "$(conns kbb)" = 0 ] && has "$D/kbb.out" "llama-bench carries build .icuda 0123456789ab., not this tree" && has "$D/kbb.out" "docs/bench.zh-TW.md"' "bench KC_BIN with another build: refused before anything connects (rc $rc)"
# --macuda-client: macuda's binary through icudad, flagged as such; its build line is libtinynv's
start_mock bm
run_script bm KC_FAKE_CLIENT="$FB" KC_FAKE_MODE=mc -- --owner-present --run-bench --macuda-client; rc=$?
check '[ $rc = 0 ] && has "$D/bm.out" "VERDICT: PASS (bench, MACUDA.S BINARY through icudad (libtinynv 7d3177c, not iCuda.s build): pp256 12113.35 ± 329.82 t/s, tg128 282.40 ± 20.76 t/s" && case "$(logdir bm)" in *-bench-macuda) true ;; *) false ;; esac' \
  "run-bench --macuda-client: PASS, flagged as macuda's binary (rc $rc; $D/bm.out)"
check '! has "$(logdir bm)/client.err" "^fake-bench: env TINYNV_FW_DIR=" && has "$(logdir bm)/client.err" "card_fakeclient: env TINYGPU_APP=/nonexistent/"' "macuda's binary gets no TINYNV_FW_DIR (it has its own) and a TINYGPU_APP that starts nothing"
for c in "mcnone:no '[tinycudart] libtinynv build' line" "gpu:no '[tinycudart] libtinynv build' line" "cpu:CUDA did not initialize"; do
  m=${c%%:*} why=${c#*:}
  start_mock "bm-$m"
  run_script "bm-$m" KC_FAKE_CLIENT="$FB" KC_FAKE_MODE="$m" -- --owner-present --run-bench --macuda-client; rc=$?
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/bm-$m.out" | grep -qF -- "$why"' "macuda-client $m: FAIL naming '$why' (rc $rc)"
done
env TMPDIR="$D/bnd/" bash "$SCRIPT" --macuda-client > "$D/bnd0.out" 2>&1; rc=$?
check '[ $rc = 2 ] && has "$D/bnd0.out" "goes with --run-bench only"' "--macuda-client alone is refused"
env TMPDIR="$D/bnd/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$SCRIPT" --dry-run --run-bench > "$D/bnd.out" 2>&1
env -u ICUDA_FW_DIR TMPDIR="$D/bnd/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$SCRIPT" --dry-run --run-model > "$D/bnd-fw.out" 2>&1
check 'has "$D/bnd.out" "client          $HERE/build/first-model/sm_86/bin/llama-bench" && has "$D/bnd.out" "$HERE/build/first-model/sm_86/bin/llama-bench -m .*qwen2.5-0.5b-instruct-q8_0.gguf -ngl 99 -p 256 -n 128 -r 3" && has "$D/bnd.out" "no pairing check" && has "$D/bnd-fw.out" "TINYNV_FW_DIR=$HERE/build/firmware "' \
  "dry runs: iCuda's bench and model, with build/firmware as the default"
env TMPDIR="$D/bnd/" KC_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" KC_BIN="$D/mcbin" bash "$SCRIPT" --dry-run --run-bench --macuda-client > "$D/bndm.out" 2>&1
check 'has "$D/bndm.out" "client          $D/mcbin/llama-bench-null" && has "$D/bndm.out" "MACUDA.S binary"' "--dry-run --run-bench --macuda-client: macuda's llama-bench-null"

echo "23: test/card/macuda-bench.sh (the macuda baseline, straight on the socket) on a mock: PASS only on the card with both rows"
# the stand-in binary: fake-bench.sh with FB_MODE (not a TINYNV_ variable, so the scrub keeps it), followed after its exit
# by a macuda commit id and an sm_86 cubin, so bin-sm.py and the build-id lookup see what they see in macuda's binary
MBS="$HERE/test/card/macuda-bench.sh"
mkdir -p "$D/mbbin"
{ cat "$FB"; printf '\n%s\n' "$MB_COMMIT"; cat "$CUBIN_KERNELS/copy1d.sm_86.cubin"; } > "$D/mbbin/llama-bench-null"; chmod +x "$D/mbbin/llama-bench-null"
mkdir -p "$D/mb120"
{ cat "$FB"; cat "$CUBIN_KERNELS/copy1d.sm_86.cubin" "$CUBIN_KERNELS/copy1d.sm_120.cubin"; } > "$D/mb120/llama-bench-null"; chmod +x "$D/mb120/llama-bench-null"
# run_mb NAME [ENV=VAL ...] -- ARGS...: macuda-bench.sh with the case's fake TMPDIR and the test-only stubs
run_mb() {
  local name=$1; shift
  local envs=()
  while [ "$1" != "--" ]; do envs+=("$1"); shift; done; shift
  [ -f "$D/$name/preflight.sh" ] || make_preflight "$name" ok
  env TMPDIR="$D/$name/" MB_TEST_GIT_REPO="$D/mbrepo" MB_TEST_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" MB_LOGROOT="$D/$name/logs" MB_PREFLIGHT="$D/$name/preflight.sh" MB_BIN="$D/mbbin" \
    MB_SERVER_PGREP="mock_tg --listen $D/$name/tinygpu.sock" MB_GPU_PGREP="mb-fake-gpu-$name-$$" MB_KERNLOG=0 \
    FB_MC=1 ${envs[@]+"${envs[@]}"} bash "$MBS" "$@" >"$D/$name.out" 2>&1
}
mbdir() { ls -d "$D/$1"/logs/macuda-bench-* 2>/dev/null | head -1; }
start_mock mb
run_mb mb FB_MODE=mc TINYNV_ARCH_CHECK=0 TINYCUBLAS_TC=0 -- --owner-present --foreground; rc=$?
L=$(mbdir mb)
check '[ $rc = 0 ] && has "$D/mb.out" "VERDICT: PASS (macuda baseline: pp256 12113.35 ± 329.82 t/s, tg128 282.40 ± 20.76 t/s on the GA106, libtinynv 7d3177c)"' "macuda-bench on the mock: PASS (rc $rc; $D/mb.out)"
check 'has "$D/mb.out" "libtinynv build id(s) it carries that are macuda commits: $MB_COMMIT" && has "$D/mb.out" "llama-bench-null -m .*qwen2.5-0.5b-instruct-q8_0.gguf -ngl 99 -p 256 -n 128 -r 3"' "the build id named, and macuda's own bench arguments"
check '[ -n "$L" ] && has "$L/bench.err" "card_fakeclient: env TINYNV_SOCKET=$D/mb/tinygpu.sock" && ! grep -q "^fake-bench: env TINYNV_ARCH_CHECK\|^fake-bench: env TINYCUBLAS_TC" "$L/bench.err" && has "$D/mb.out" "inherited env (scrubbed for the bench): TINYNV_ARCH_CHECK=0"' \
  "straight on the server's socket; the caller's TINYNV_*/TINYCUBLAS_* scrubbed (and said so)"
check 'has "$D/mb.out" "TinyGPU server pid after: [0-9]* (before: [0-9]*); socket held by [0-9]* on 1 descriptor" && [ "$(grep -c "^call" "$D/mb/pf-env.txt")" = 2 ] && has "$L/DONE" "exit=0"' "preflight before and after, the server pid and its socket checked, DONE written"
check '[ "$(conns mb)" = 1 ] && ! has "$D/mb.mock.log" "BUS MASTER ON"' "one session on the mock (the bench's), not left mastering"
for c in "cpu:CUDA did not initialize" "notg:0 'tg128' row(s)" "exit1:the bench exited 1, not 0" "gpu:no '[tinycudart] libtinynv build' line"; do
  m=${c%%:*} why=${c#*:}
  start_mock "mb-$m"
  run_mb "mb-$m" FB_MODE="$m" $([ "$m" = gpu ] && echo FB_MC=0) -- --owner-present --foreground; rc=$?
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/mb-$m.out" | grep -qF -- "$why" && { [ "$m" = gpu ] || ! grep -F "VERDICT: FAIL (" "$D/mb-$m.out" | grep -qF "libtinynv build"; }' "macuda-bench $m: FAIL naming '$why' and only that (rc $rc)"
done
make_preflight mbpf abort
start_mock mbpf
run_mb mbpf FB_MODE=mc -- --owner-present --foreground; rc=$?
check '[ $rc = 1 ] && has "$D/mbpf.out" "preflight did not say VERDICT: OK" && [ "$(conns mbpf)" = 0 ]' "preflight ABORT: refused, nothing connects (rc $rc)"
mkdir -p "$D/mbns"
run_mb mbns FB_MODE=mc -- --owner-present --foreground; rc=$?
check '[ $rc = 1 ] && has "$D/mbns.out" "no TinyGPU server process matches .* (this script never starts one)" && [ ! -e "$D/mbns/tinygpu.sock" ]' "no server: refused, and none started (rc $rc)"
start_mock mb120
run_mb mb120 FB_MODE=mc MB_BIN="$D/mb120" -- --owner-present --foreground; rc=$?
check '[ $rc = 1 ] && has "$D/mb120.out" "is not sm_86 code only" && [ "$(conns mb120)" = 0 ]' "a binary with sm_120 code: refused before it runs (rc $rc)"
run_mb mbo FB_MODE=mc -- --foreground; rc=$?
check '[ $rc = 1 ] && has "$D/mbo.out" "only with the owner present"' "no --owner-present: refused"
# detached, as the real run launches
start_mock mbd
run_mb mbd FB_MODE=mc -- --owner-present; rc=$?
MD=$(mbdir mbd)
( eval "$(sed -n 's/^  watch: *//p' "$D/mbd.out")" ) > "$D/mbd.watch" 2>&1
check '[ $rc = 0 ] && has "$D/mbd.out" "running DETACHED, pid" && has "$D/mbd.watch" "VERDICT: PASS (macuda baseline" && has "$MD/DONE" "exit=0" && has "$MD/run.log" "VERDICT: PASS"' "detached launch: returns at once, the watch command prints DONE's PASS (rc $rc)"
env -u MB_TEST_MODEL TMPDIR="$D/mbdry/" MACUDA=/nonexistent MB_MODEL="$D/absent-model" bash "$MBS" --dry-run > "$D/mb-model-missing.out" 2>&1; rc=$?
check '[ "$rc" = 1 ] && has "$D/mb-model-missing.out" "run bash .*toolchain/fetch-model.sh"' "bench dry-run explains how to fetch an explicit missing model"
env TMPDIR="$D/mbdry/" MB_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$MBS" --dry-run > "$D/mbdry.out" 2>&1; rc=$?
check '[ $rc = 0 ] && has "$D/mbdry.out" "pick-bin.sh.*/llama-bench-null -m .*qwen2.5-0.5b-instruct-q8_0.gguf -ngl 99 -p 256 -n 128 -r 3" && ! has "$D/mbdry.out" "tools/nv_quiesce.sh" && [ ! -e "$D/mbdry" ]' "macuda-bench --dry-run: the plan, macuda's binary and parameters, nothing created"
env TMPDIR="$D/mbdry/" MB_MODEL="$D/qwen2.5-0.5b-instruct-q8_0.gguf" bash "$MBS" --dry-run --quiesce > "$D/mbdryq.out" 2>&1
check 'has "$D/mbdryq.out" "tools/nv_quiesce.sh"' "--dry-run --quiesce shows the cold stop"

echo "24: --record-boot: iCuda's bootrec recorded through icudad; PASS only with a complete, checked trace, one boot attempt and a clean replay"
# fake-bootrec MODE wraps the REAL build/bootrec (so ICUDA_RECORD's path through the scrubbed environment, the recorder
# and the atexit finish are the real ones). The mock is not a card: bootrec turns bus mastering on through icudad and
# its open then fails on the mock's registers, so the stand-in reports the boot the card would. gpu must PASS; each
# other mode changes one thing that must not.
FR="$D/fake-bootrec.sh"
cat > "$FR" <<EOF
#!/bin/bash
m=\$1
env | grep -E '^(TINYNV_|ICUDA_|ICUDAD_)' | sed 's/^/fake-bootrec: env /' >&2
if [ "\$m" = notrace ]; then echo "[bootrec] libicuda build $EXPECT" >&2; "$B/card_fakeclient" finish > /dev/null
else "$B/bootrec" 2>&1 > /dev/null | grep -Ev '^bootrec: ' >&2; fi
[ "\$m" = retry ] && echo "tinynv: boot attempt 1 did not finish (gsp-rm never sent its start-up notice); tearing the firmware down and booting again" >&2
[ "\$m" = badblob ] && perl -e 'open(my \$f, "+<", shift) or die; binmode \$f; read(\$f, my \$c, 1); seek(\$f, 0, 0); print \$f chr(ord(\$c) ^ 1)' "\$ICUDA_RECORD.blob"
[ "\$m" = failboot ] && { echo "bootrec: boot failed: the mock is not a card" >&2; exit 1; }
echo "bootrec: device GA106" >&2; echo "bootrec: booted; 11904 MB under the memory manager" >&2
exit 0
EOF
chmod +x "$FR"
# the replay's stand-in (KC_FAKE_REPLAY): the mock's trace is an open that failed on the mock's registers, which the real
# test_dev rightly fails (the last case below runs it), so a passing replay is the card's, said by a stub. MODE: pass;
# diverge (the card trace's first run, 2026-11-21); liar (exit 0 and 'all checks passed', but 1 divergence).
make_replay() {
  local f="$D/fake-replay-$1.sh"
  { echo '#!/bin/sh'; echo "echo \"\$1\" > \"$D/fake-replay-$1.arg\""
    case $1 in
    pass) echo 'echo "replay (fast): 42995 of 70882 recorded operations reproduced, 4 tolerated, 0 divergences"; echo "all checks passed"; exit 0' ;;
    diverge) echo 'echo "replay (fast): 42994 of 70882 recorded operations reproduced, 5 tolerated, 1 divergences"'
             echo 'echo "  first divergence: no recorded config read of 0x4 (size 2) near line 2189"; echo "4 checks failed"; exit 1' ;;
    liar) echo 'echo "replay (fast): 42994 of 70882 recorded operations reproduced, 5 tolerated, 1 divergences"; echo "all checks passed"; exit 0' ;;
    esac; } > "$f"
  chmod +x "$f"
  echo "$f"
}
start_mock rb
run_script rb KC_FAKE_CLIENT="$FR" KC_FAKE_MODE=gpu KC_FAKE_REPLAY="$(make_replay pass)" ICUDA_RECORD=/tmp/not-this-one TINYNV_START_RESET=1 -- --owner-present --record-boot; rc=$?
L=$(logdir rb)
check '[ $rc = 0 ] && has "$D/rb.out" "VERDICT: PASS (record boot: the card booted through icudad"' "record-boot: PASS (rc $rc; $D/rb.out)"
check 'case "$L" in *-record) true ;; *) false ;; esac && [ -f "$L/boot.trace" ] && [ -f "$L/boot.blob" ] && [ ! -e "$L/boot.trace.part" ] && has "$L/boot.trace" "^# icuda-record: complete"' \
  "the trace is complete under the run directory ($L/boot.trace)"
check 'has "$L/client.err" "^fake-bootrec: env ICUDA_RECORD=$L/boot\$" && [ "$(grep -c "^fake-bootrec: env " "$L/client.err")" = 3 ] && ! has "$L/client.err" "not-this-one" && ! has "$L/client.err" "TINYNV_START_RESET"' \
  "the client's environment: the caller's ICUDA_RECORD and knobs scrubbed; TINYNV_FW_DIR, ICUDA_RECORD (this run's) and TINYNV_SOCKET only"
check 'has "$D/rb.out" "complete, parses, every read matches its blob" && has "$D/rb.out" "replay (test_dev, gated):                exit 0: replay (fast): 42995 of 70882" && has "$D/rb.out" "ICUDA_TRACE=$L/boot ICUDA_FW_DIR=" && [ "$(cat "$D/fake-replay-pass.arg")" = "$L/boot" ]' \
  "the trace checked, the replay run offline on this run's trace and gated, the next command printed"
check '! has "$L/boot.trace" "^# env TINYNV_START_RESET" && [ ! -e "$L/cpu-ref.out" ]' "no CPU reference run, no caller knob in the trace"
for c in "badblob:no complete, checked trace" "notrace:the recorder did not report a finished trace" "failboot:the client exited 1, not 0"; do
  m=${c%%:*} why=${c#*:}
  start_mock "rb-$m"
  run_script "rb-$m" KC_FAKE_CLIENT="$FR" KC_FAKE_MODE="$m" -- --owner-present --record-boot; rc=$?
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/rb-$m.out" | grep -qF -- "$why" && has "$D/rb-$m.out" "clear on the stop verified: yes"' "$m: FAIL naming '$why', icudad still cleared (rc $rc; $D/rb-$m.out)"
done
# the replay is a gate: a replay that diverges, one that says it passed while reporting a divergence, and the real
# test_dev on the mock's trace (an open that failed: 1 check failed) each turn the verdict to FAIL, the trace kept
for m in diverge liar real; do
  start_mock "rbp-$m"
  if [ "$m" = real ]; then run_script "rbp-$m" KC_FAKE_CLIENT="$FR" KC_FAKE_MODE=gpu -- --owner-present --record-boot; rc=$?
  else run_script "rbp-$m" KC_FAKE_CLIENT="$FR" KC_FAKE_MODE=gpu KC_FAKE_REPLAY="$(make_replay "$m")" -- --owner-present --record-boot; rc=$?; fi
  L=$(logdir "rbp-$m")
  check '[ $rc = 1 ] && grep -F "VERDICT: FAIL (" "$D/rbp-$m.out" | grep -qF "the replay of the recording failed" && grep -F "VERDICT: FAIL (" "$D/rbp-$m.out" | grep -qF "ICUDA_TRACE=$L/boot" && [ -f "$L/boot.trace" ] && has "$D/rbp-$m.out" "clear on the stop verified: yes"' \
    "replay $m: FAIL naming the failed replay and the kept trace, icudad still cleared (rc $rc; $D/rbp-$m.out)"
done
check 'grep -F "VERDICT: FAIL (" "$D/rbp-diverge.out" | grep -qF "first divergence: no recorded config read of 0x4 (size 2) near line 2189"' \
  "the FAIL carries the replay's first divergence"
start_mock rbr
run_script rbr KC_FAKE_CLIENT="$FR" KC_FAKE_MODE=retry -- --owner-present --record-boot; rc=$?
check '[ $rc = 2 ] && has "$D/rbr.out" "VERDICT: INCONCLUSIVE (record boot: the boot needed another attempt"' "a retried boot: INCONCLUSIVE, record again (rc $rc)"
start_mock rbx
run_script rbx KC_FAKE_CLIENT="$FR" KC_FAKE_MODE=gpu -- --owner-present --record-boot --run-model; rc=$?
check '[ $rc = 2 ] && has "$D/rbx.out" "separate runs; pick one" && [ "$(conns rbx)" = 0 ]' "--record-boot with --run-model: refused (rc $rc)"
env TMPDIR="$D/rbd/" bash "$SCRIPT" --dry-run --record-boot > "$D/rbd.out" 2>&1
check 'has "$D/rbd.out" "client          $HERE/build/bootrec" && grep -q "ICUDA_RECORD=.*/card-fault-[0-9-]*-record/boot" "$D/rbd.out" && has "$D/rbd.out" "bootrec --check" && has "$D/rbd.out" "drv/test_dev"' \
  "--dry-run --record-boot: bootrec, ICUDA_RECORD in the run directory, the check and the replay"
mkdir -p "$D/rbd-missing/icuda/test/card" "$D/rbd-missing/icuda/toolchain"; cp "$SCRIPT" "$D/rbd-missing/icuda/test/card/kill-client.sh"; cp "$HERE/toolchain/lib.sh" "$HERE/toolchain/pins.env" "$D/rbd-missing/icuda/toolchain/"
TMPDIR="$D/rbd/" bash "$D/rbd-missing/icuda/test/card/kill-client.sh" --dry-run --record-boot > "$D/rbd-missing.out" 2>&1; rc=$?
check '[ "$rc" = 0 ] && has "$D/rbd-missing.out" "bootrec.*MISSING" && has "$D/rbd-missing.out" "make -j2 build/bootrec build/drv/test_dev" && ! has "$D/rbd-missing.out" "pipeline command"' \
  "missing --record-boot artifacts get the bootrec-specific build hint and a full plan"

# ---- stage 3 (--kill-icudad): icudad under icuda-supervise, icudad itself SIGKILLed mid-writes
sups() { pgrep -f "icuda-supervise --bmclear .* --sock $D/$1/tinygpu.sock" | wc -l | tr -d ' '; }
icudads3() { pgrep -f "icudad --card --confirm-start --listen /tmp/icuda-card\..* --upstream $D/$1/tinygpu.sock" | wc -l | tr -d ' '; }
line_of() { grep -n -- "$2" "$1" 2>/dev/null | head -1 | cut -d: -f1; }

echo "21: stage 3: icudad SIGKILLed mid-writes with bus mastering on and DMA mapped: the supervisor's clear, PASS"
start_mock s3
run_script s3 ICUDA_BMCLEAR_REAL_OK=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad
rc=$?
L=$(logdir s3)
check '[ $rc = 0 ] && has "$D/s3.out" "VERDICT: PASS (icudad died of SIGKILL mid-decode with bus mastering on; the supervisor.s one-shot clear read it back off"' "exit 0 and PASS (got $rc; $D/s3.out)"
check 'has "$D/s3.out" "kill-to-verified-clear upper bound: [0-9]* ms (limit 5000 ms): yes"' "stage 3 measures and meets the five-second bound"
check 'case "$L" in *-killicudad) true ;; *) false ;; esac' "the run directory says stage 3 ($L)"
check 'has "$D/s3.out" "SIGKILL sent to icudad (pid [0-9]*): kill exit 0" && has "$D/s3.out" "gates before the kill: all met"' "the gates held and the kill went to icudad, not the client"
check 'has "$L/icudad.log" "icuda-supervise.*: one-shot clear exited 0 after .* ms: bus master read back OFF" && [ "$(line_of "$L/icudad.log" "one-shot clear exited 0")" -lt "$(line_of "$L/icudad.log" "icudad started, pid")" ]'   "the supervisor's clear first ran and verified before icudad started"
check 'has "$L/icudad.log" "card: upstream .* allowed by --card and ICUDAD_REAL_CARD_OK=1" && has "$L/icudad.log" "upstream session 1 confirmed in"' "icudad --card --confirm-start under the supervisor"
check 'has "$D/s3.out" "bus master on at the clear.s first read: yes (0x0006)" && has "$D/s3.out" "the supervisor:                          exit 1, verified: yes"'   "bus mastering was on when the supervisor's clear read it, and the supervisor exited 1 after verifying"
check 'has "$L/icudad.log" "died of SIGKILL (signal 9)" && has "$L/icudad.log" "icuda-bmclear\[[0-9]*\]: exit 0: PCI_COMMAND read 0x0006"' "the supervisor saw the SIGKILL and its clear read 0x0006, wrote, read back"
E=$(line_of "$D/s3.mock.log" "BUS MASTER ON"); W=$(awk -v n="${E:-0}" 'NR > n && /PCI_COMMAND=0x0002 after CFG_WRITE/ { print NR; exit }' "$D/s3.mock.log")
check '[ -n "$E" ] && [ -n "$W" ] && [ "$(sed -n "s/.*mock: PCI_COMMAND=\(0x[0-9a-f]*\).*/\1/p" "$D/s3.mock.log" | tail -1)" = 0x0002 ]'   "on the mock: icudad's session ended with bus master on (the window stage 3 measures), then the clear's session cleared it; ends 0x0002"
check 'has "$L/after-read.txt" "pci_command_before=0x0002" && has "$D/s3.out" "bit 2 clear: yes"' "the independent read shows bit 2 clear"
check '[ "$(sups s3)" = 0 ] && [ "$(icudads3 s3)" = 0 ] && has "$L/DONE" "exit=0"' "no supervisor, no icudad left; DONE exit 0"
check '! has "$L/icudad.log" "SIGTERM" && has "$D/s3.out" "client exit status"' "no SIGTERM anywhere; the client's end recorded"

echo "22: stage 3 refusals: no ICUDA_BMCLEAR_REAL_OK, or --no-kill with --kill-icudad: nothing connects"
start_mock s3ref
run_script s3ref ICUDA_BMCLEAR_REAL_OK= -- --owner-present --kill-icudad; r1=$?
check '[ $r1 = 1 ] && has "$D/s3ref.out" "refusing: stage 3 needs ICUDA_BMCLEAR_REAL_OK=1"' "no clear opt-in: refused (rc $r1)"
run_script s3ref ICUDA_BMCLEAR_REAL_OK=1 -- --owner-present --kill-icudad --no-kill; r2=$?
check '[ $r2 = 2 ] && has "$D/s3ref.out" "two different stages"' "--no-kill with --kill-icudad: usage (rc $r2)"
check '[ "$(conns s3ref)" = 0 ]' "nothing connected to the server"

echo "23: stage 3 on a card that keeps mastering after icudad's death (bmstuck): the supervisor's clear fails: FAIL"
start_mock s3stuck MOCK_TG_FAULT=bmstuck
run_script s3stuck ICUDA_BMCLEAR_REAL_OK=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad
rc=$?
L=$(logdir s3stuck)
check '[ $rc = 1 ] && has "$D/s3stuck.out" "VERDICT: FAIL (the supervisor.s one-shot clear did not verify bus master off (supervisor exit 3)"' "exit 1, FAIL (got $rc)"
check 'has "$D/s3stuck.out" "!!!!! the supervisor.s clear did NOT verify bus master off: run the one-shot clear now: ICUDA_BMCLEAR_REAL_OK=1 .*icuda-bmclear --sock"' "it says so, with the one-shot clear to run"
check 'has "$L/icudad.log" "one-shot clear exited 7"' "the clear said bit 2 is still set"
check '[ "$(sups s3stuck)" = 0 ] && [ "$(icudads3 s3stuck)" = 0 ]' "nothing left running"

echo "24: stage 3 --dry-run, and the GPU-process pattern covers the supervisor and the clear"
start_mock s3dry
run_script s3dry -- --dry-run --kill-icudad; rc=$?
check '[ $rc = 0 ] && has "$D/s3dry.out" "stage 3 (phase 1; only after stage 2 PASSed" && has "$D/s3dry.out" "icuda-supervise --bmclear .* --sock $D/s3dry/tinygpu.sock --grace-s 100 --clear-deadline-ms 20000 -- .*icudad --card --confirm-start --listen"'   "the plan shows stage 3's supervisor command (rc $rc)"
check '[ "$(conns s3dry)" = 0 ] && [ "$(sups s3dry)" = 0 ]' "nothing ran"
check 'grep "^GPU_PAT=" "$SCRIPT" | grep -q "icuda-supervise|icuda-bmclear"' "an installed supervisor or a running clear makes preflight refuse (GPU_PAT)"

echo "25: stage 3 with the kernel log reader on (the stream split at the clear's mark, log show from it): PASS, 0 lines after"
start_mock s3k
run_script s3k ICUDA_BMCLEAR_REAL_OK=1 KC_KERNLOG=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
L=$(logdir s3k)
check '[ $rc = 0 ] && has "$D/s3k.out" "VERDICT: PASS"' "PASS (got $rc)"
check 'has "$D/s3k.out" "kernel DART fault lines: 0 before the kill.s second, 0 from that second in the stream, 0 in log show since 20" && [ -f "$L/kern-show-after.log" ]' "the split and the second reading ran: 0 and 0"
check 'has "$D/s3k.out" "kernel DART fault lines:                 before the kill.s second 0, from it 0"' "the result shows both counts"
check 'has "$D/s3k.out" "icuda-bmclear\[[0-9]*\]: served: PCI_COMMAND read 0x0006"' "the supervisor's clear lines after icudad's start are shown"

# A fault during ordinary operation cannot be attributed to a later kill.
cat > "$D/fake-kernel-log" <<'FAKELOG'
#!/bin/bash
if [ "$1" = stream ]; then
  printf '%s.000 kernel[0]: DART exception before clear\n' "$(date -v-1M '+%Y-%m-%d %H:%M:%S')"
  exec sleep 60
fi
exit 0
FAKELOG
chmod +x "$D/fake-kernel-log"
start_mock s3dart
make_preflight s3dart ok-then-abort
run_script s3dart ICUDA_BMCLEAR_REAL_OK=1 KC_KERNLOG=1 KC_KERNLOG_CMD="$D/fake-kernel-log" KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
check '[ $rc = 1 ] && has "$D/s3dart.out" "VERDICT: FAIL"' "an earlier fault and DART-only preflight abort fail the run (rc $rc)"
check 'has "$D/s3dart.out" "kernel DART fault lines: 1 before the kill.s second, 0 from that second"' "the fake kernel fault is classified before the mark"
start_mock s3dartclean
run_script s3dartclean ICUDA_BMCLEAR_REAL_OK=1 KC_KERNLOG=1 KC_KERNLOG_CMD="$D/fake-kernel-log" KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
check '[ $rc = 1 ] && has "$D/s3dartclean.out" "DART fault line(s) before the kill"' "an earlier fault fails even when preflight is OK (rc $rc)"
env TMPDIR="$REALTMP" KC_KERNLOG_CMD="$D/fake-kernel-log" bash "$SCRIPT" --dry-run > "$D/s3-real-knob.out" 2>&1; rc=$?
check '[ $rc = 1 ] && has "$D/s3-real-knob.out" "refusing: test-only override(s) KC_KERNLOG_CMD="' "a fake kernel reader is refused on the real socket"
fi

# Each case changes just one post-kill observation. The script still runs against a private mock server.
if [ "$Q4_CASE" = all ] || [ "$Q4_CASE" = stream ]; then
  cat > "$D/q4-stream" <<'FAKE'
#!/bin/bash
if [ "$1" = stream ]; then
  printf '%s.000 kernel[0]: DART exception after kill\n' "$(date -v+1M '+%Y-%m-%d %H:%M:%S')"
  exec sleep 60
fi
exit 0
FAKE
  chmod +x "$D/q4-stream"
  start_mock q4stream
  run_script q4stream ICUDA_BMCLEAR_REAL_OK=1 KC_KERNLOG=1 KC_KERNLOG_CMD="$D/q4-stream" KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
  check '[ "$rc" = 1 ] && has "$D/q4stream.out" "DART fault line(s) after the clear"' "a post-kill stream fault fails stage 3 (rc $rc)"
fi
if [ "$Q4_CASE" = all ] || [ "$Q4_CASE" = show ]; then
  cat > "$D/q4-show" <<'FAKE'
#!/bin/bash
if [ "$1" = stream ]; then exec sleep 60; fi
if [ "$1" = show-after ]; then printf '%s.000 kernel[0]: DART exception after kill\n' "$2"; fi
exit 0
FAKE
  chmod +x "$D/q4-show"
  start_mock q4show
  run_script q4show ICUDA_BMCLEAR_REAL_OK=1 KC_KERNLOG=1 KC_KERNLOG_CMD="$D/q4-show" KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
  check '[ "$rc" = 1 ] && has "$D/q4show.out" "DART fault line(s) after the clear"' "a post-kill log-show fault fails stage 3 (rc $rc)"
fi
if [ "$Q4_CASE" = all ] || [ "$Q4_CASE" = preflight ]; then
  start_mock q4pre
  make_preflight q4pre ok-then-abort
  run_script q4pre ICUDA_BMCLEAR_REAL_OK=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
  check '[ "$rc" = 1 ] && has "$D/q4pre.out" "preflight afterwards did not say VERDICT: OK"' "post-kill preflight abort fails stage 3 (rc $rc)"
fi
if [ "$Q4_CASE" = all ] || [ "$Q4_CASE" = read ]; then
  REAL_B=$B
  mkdir -p "$D/q4build"
  for x in mock_tg icudad icuda-supervise icuda-bmclear card_fakeclient; do ln -s "$REAL_B/$x" "$D/q4build/$x"; done
  cat > "$D/q4build/robench" <<'FAKE'
#!/bin/bash
case "$1" in */tinygpu.sock) echo 'pci_command_before=0x0006'; exit 3 ;; esac
exec "$Q4_REAL_ROBENCH" "$@"
FAKE
  chmod +x "$D/q4build/robench"
  B="$D/q4build"
  start_mock q4read
  run_script q4read Q4_REAL_ROBENCH="$REAL_B/robench" ICUDA_BMCLEAR_REAL_OK=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
  check '[ "$rc" = 1 ] && has "$D/q4read.out" "independent read does not show bit 2 clear"' "failed independent read fails stage 3 (rc $rc)"
  B=$REAL_B
fi
if [ "$Q4_CASE" = all ] || [ "$Q4_CASE" = time ]; then
  mkdir -p "$D/q4bin"
  cat > "$D/q4bin/sync" <<'FAKE'
#!/bin/bash
n=$(cat "$Q4_SYNC_COUNT" 2>/dev/null || echo 0); n=$((n+1)); echo "$n" > "$Q4_SYNC_COUNT"
if [ "$n" = 3 ]; then sleep 6; fi
exit 0
FAKE
  chmod +x "$D/q4bin/sync"
  start_mock q4time
  run_script q4time PATH="$D/q4bin:$PATH" Q4_SYNC_COUNT="$D/q4-sync-count" ICUDA_BMCLEAR_REAL_OK=1 KC_FAKE_MODE=dma -- --owner-present --kill-icudad; rc=$?
  check '[ "$rc" = 1 ] && has "$D/q4time.out" "kill-to-verified-clear exceeded 5000 ms"' "an excessive observed delay fails stage 3 (rc $rc)"
fi

echo "test-card-mock: $checks checks run, $fails failed (logs in $D)"
[ "$fails" = 0 ] && [ "$checks" -gt 0 ]
