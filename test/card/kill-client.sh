#!/bin/bash
# The card fault test, roadmap 1a step (3), the gate before the first model on iCuda (docs/design.zh-TW.md, 已定案的決定;
# runbook: docs/card-fault-test.zh-TW.md). A macuda GPU client works on the real card THROUGH icudad, is SIGKILLed in
# the middle of that work, and icudad alone - with macuda's own safety paths turned off for the client - must drain,
# turn bus mastering off and read it back. Then icudad is stopped, PCI_COMMAND is read straight from the server, and
# the DART state is checked. With the owner present, always.
#
#   ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present
#   test/card/kill-client.sh --dry-run          print every command of the real run, run nothing
#
# Both variables are the human's opt-in and the script sets neither: icudad gets ICUDAD_REAL_CARD_OK (and not the
# read-only one), robench's after-read gets ICUDAD_REAL_READONLY_OK (and not the card one), and the client and
# preflight get neither.
#
# THE STEPS
#   1 preflight: macuda's tools/preflight.sh says VERDICT OK; lsof shows the server's socket held by the server alone,
#     on exactly one descriptor (its listening socket: a client being served adds one; a client queued behind it shows
#     nowhere, which is why step 2's probe has a deadline); no GPU process runs (GPU_PAT); exactly one TinyGPU server
#     process for this socket, its pid recorded.
#   2 icudad --card on the server's socket, listening on a private /tmp socket. Then robench (reads only) through
#     icudad as client 1: the upstream's first reply, a PCI_COMMAND baseline, and one clear by icudad on the card with
#     nothing mapped (robench exit 3, bus master on at the baseline as the dext leaves it after its start, is noted, not
#     a stop: that clear turns it off).
#   3 the client, as client 2: macuda's llama-simple-null on qwen2.5-0.5b, -ngl 99 -n 8000 (the workload of macuda's
#     step B, logs/stepB-20261119-122456, which kept the card DMAing: a server killed mid-decode drew DART faults within
#     52 ms). Model load and decode keep DMA busy for many seconds. For this command only: TINYNV_SOCKET=icudad's
#     socket, TINYNV_EMERGENCY_BM=0 and TINYNV_WATCHDOG=0 (libtinynv pci_tinygpu.c:527-532 and :628-633, the only two
#     places libtinynv starts tinynv-bmclear) and TINYNV_BMCLEAR_HELPER=a path that does not exist, so that only icudad
#     can clear. In-process paths do not run on SIGKILL.
#   4 the kill: once the client's stdout passes TRIGGER_BYTES (decode is running), after a delay drawn from
#     [KILL_MIN_MS, KILL_MAX_MS]. Sent only if the client is alive, is the binary started here, printed libtinynv's
#     "=0: no watchdog" line, and no tinynv-bmclear runs; otherwise nothing is sent.
#   5 icudad's teardown of client 2: drain, then PCI_COMMAND read, written with bit 2 clear, read back; or WEDGED.
#     Timings printed.
#   6 SIGTERM to icudad (it clears once more and exits 0). Only after it has exited: robench straight on the server's
#     socket (exit 3 = bus master on), macuda's preflight again, and the kernel's DART lines over the whole run.
#   7 the verdict. PASS: icudad logged a verified clear for client 2, the independent read has bit 2 clear, preflight
#     says OK and the kernel logged no DART fault, the TinyGPU server's pid is unchanged (and nothing else touched
#     icudad: no client 3, no tinynv-bmclear). Two facts beside it, which the gate needs both "yes" on: the kill reached
#     a live client, and bus mastering was on when icudad read it. INCONCLUSIVE: the client ended before the kill.
#   Exit 0 PASS, 1 FAIL or stopped, 2 INCONCLUSIVE.
#
# NEVER BLIND: on anything unexpected (icudad WEDGED, a step past its deadline, icudad still up after SIGTERM, a gate
# before the kill not met, an interrupt of this script) nothing is killed or closed: the operator steps from icudad's
# header are printed with the pids, and the script stops. A WEDGED icudad is left running. icudad and the client run in
# sessions of their own (setsid), so a ^C or a closed terminal reaches neither. The traps signal nothing but the
# kernel-log reader this script started.
#
# Knobs (environment). Tuning, allowed on the real run: KC_TRIGGER_BYTES (400), KC_KILL_MIN_MS (1000), KC_KILL_MAX_MS
# (4000), KC_TRIGGER_TIMEOUT_S (180), KC_TEARDOWN_TIMEOUT_S (120, must exceed icudad's drain + 3 x clear + reconnect),
# KC_STOP_TIMEOUT_S (120), KC_BIN (default: macuda tools/pick-bin.sh), KC_MODEL, KC_TOKENS (8000), KC_LOGROOT
# (default: logs/ in this tree), MACUDA (default: ../macuda), ICUDA_BUILD (default: build/), ICUDAD_*_MS (icudad's).
# TEST-ONLY, refused when the server socket is the real one: KC_PREFLIGHT (a preflight stand-in), KC_SERVER_PGREP,
# KC_GPU_PGREP, KC_FAKE_CLIENT (a binary run in place of llama-simple-null, with KC_FAKE_MODE as its argument),
# KC_KERNLOG=0 (no kernel log).
set -u

usage() { sed -n '9,10p' "$0" | sed 's/^# *//' >&2; exit "${1:-2}"; }
DRY=0 OWNER=0
for a in "$@"; do
  case $a in
  --dry-run) DRY=1 ;;
  --owner-present) OWNER=1 ;;
  -h|--help) usage 0 ;;
  *) echo "kill-client: unknown argument $a" >&2; usage 2 ;;
  esac
done

HERE=$(cd "$(dirname "$0")/../.." && pwd)
B=${ICUDA_BUILD:-$HERE/build}
MACUDA=${MACUDA:-$(cd "$HERE/.." && pwd)/macuda}
# a refusal before anything was started (icudad included); also into run.log once the log directory exists
die0() { echo "kill-client: $*" >&2; [ -n "${D:-}" ] && [ -d "$D" ] && echo "$(date +%H:%M:%S) kill-client: REFUSED: $*" >> "$D/run.log"; exit 1; }
[ -n "${TMPDIR:-}" ] || die0 "TMPDIR is not set: the server's socket is \${TMPDIR}tinygpu.sock"
SOCK=${TMPDIR%/}/tinygpu.sock

# Is SOCK the real server's socket (the user's Darwin temp dir, whatever TMPDIR says)? Test-only knobs are refused then.
canon_dir() { (cd "$1" 2>/dev/null && pwd -P) || printf '%s\n' "$1"; }
REAL_TMP=$(getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)
IS_REAL=0
if [ -n "$REAL_TMP" ] && [ "$(canon_dir "$(dirname "$SOCK")")" = "$(canon_dir "$REAL_TMP")" ]; then IS_REAL=1; fi
TEST_KNOBS=
for k in KC_PREFLIGHT KC_SERVER_PGREP KC_GPU_PGREP KC_FAKE_CLIENT KC_FAKE_MODE KC_KERNLOG; do
  eval "v=\${$k-}"
  [ -n "$v" ] && TEST_KNOBS="$TEST_KNOBS $k=$v"
done
if [ "$IS_REAL" = 1 ] && [ -n "$TEST_KNOBS" ]; then
  die0 "refusing: test-only override(s)$TEST_KNOBS with the real server's socket $SOCK"
fi

PREFLIGHT=${KC_PREFLIGHT:-$MACUDA/tools/preflight.sh}
SERVER_PAT=${KC_SERVER_PGREP:-^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server $SOCK\$}
GPU_PAT=${KC_GPU_PGREP:-'(^|/)(llama-[a-z-]+|sd-cli[a-z-]*|test-backend-ops[a-z-]*|tinynv-bmclear|tinynv-smi|icudad|robench|tgbench)( |$)|nv_shim_step|tools/(serve|disagg-[a-z]+)\.sh|nvmini\.py|nv_e[0-9]_[a-z]+\.py|nv_quiesce'}
BMCLEAR_PAT='(^|/)tinynv-bmclear( |$)'
TRIGGER_BYTES=${KC_TRIGGER_BYTES:-400}
KILL_MIN=${KC_KILL_MIN_MS:-1000}
KILL_MAX=${KC_KILL_MAX_MS:-4000}
TRIGGER_TIMEOUT=${KC_TRIGGER_TIMEOUT_S:-180}
TEARDOWN_TIMEOUT=${KC_TEARDOWN_TIMEOUT_S:-120}
STOP_TIMEOUT=${KC_STOP_TIMEOUT_S:-120}
KERNLOG=${KC_KERNLOG:-1}
TOKENS=${KC_TOKENS:-8000}
MODEL=${KC_MODEL:-$MACUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf}
PROMPT="Write a very long, detailed history of the Thunderbolt bus, chapter by chapter."
LOGROOT=${KC_LOGROOT:-$HERE/logs}
for n in TRIGGER_BYTES KILL_MIN KILL_MAX TRIGGER_TIMEOUT TEARDOWN_TIMEOUT STOP_TIMEOUT TOKENS; do
  eval "v=\$$n"
  case $v in ''|*[!0-9]*) die0 "$n must be a whole number (got '$v')" ;; esac
done
[ "$KILL_MIN" -le "$KILL_MAX" ] || die0 "KC_KILL_MIN_MS ($KILL_MIN) is above KC_KILL_MAX_MS ($KILL_MAX)"
[ "$KILL_MAX" -le 600000 ] || die0 "KC_KILL_MAX_MS above 600000"
# icudad's teardown of a killed client takes at most drain + 3 x clear + reconnect (icudad.c header): wait longer
ms_env() { eval "v=\${$1:-}"; case $v in ''|*[!0-9]*) echo "$2" ;; *) echo "$v" ;; esac; }
WORST_S=$(( ( $(ms_env ICUDAD_DRAIN_MS 30000) + 3 * $(ms_env ICUDAD_CLEAR_MS 5000) + $(ms_env ICUDAD_RECONNECT_MS 10000) ) / 1000 + 10 ))
[ "$TEARDOWN_TIMEOUT" -ge "$WORST_S" ] || die0 "KC_TEARDOWN_TIMEOUT_S=$TEARDOWN_TIMEOUT is under icudad's worst teardown plus 10 s ($WORST_S s)"

# the client: macuda's llama-simple-null, or (mock rehearsal) the fake client
if [ -n "${KC_FAKE_CLIENT:-}" ]; then
  CLIENT_BIN=$KC_FAKE_CLIENT
  CLIENT_ARGS=("${KC_FAKE_MODE:-dma}")
else
  if [ -n "${KC_BIN:-}" ]; then BIN=$KC_BIN
  elif [ "$DRY" = 1 ]; then BIN="\$(sh $MACUDA/tools/pick-bin.sh)"
  else BIN=$(sh "$MACUDA/tools/pick-bin.sh") || die0 "macuda's pick-bin.sh found no binaries for the connected card (set KC_BIN)"
  fi
  CLIENT_BIN=$BIN/llama-simple-null
  CLIENT_ARGS=(-m "$MODEL" -ngl 99 -n "$TOKENS" "$PROMPT")
fi
HELPER=
for h in "$MACUDA"/cuda-shim/build/shim*/nv/tinynv-bmclear; do [ -x "$h" ] && { HELPER=$h; break; }; done
HELPER=${HELPER:-$MACUDA/cuda-shim/build/shim-<arch>/nv/tinynv-bmclear}

STAMP=$(date +%Y%m%d-%H%M%S)
D=$LOGROOT/card-fault-$STAMP
if [ "$DRY" = 1 ]; then LDIR=/tmp/icuda-card.XXXXXX; else LDIR=; fi
LISTEN=${LDIR:+$LDIR/icudad.sock}
NOHELPER=$D/no-bmclear-helper   # never created: macuda's helper path points at nothing

# every command the run uses, built once, so the plan printed by --dry-run is what runs
KPRED='eventMessage CONTAINS "DART" OR eventMessage CONTAINS "apciec" OR eventMessage CONTAINS "Read Response"'
KSTART=
SETSID=(perl -MPOSIX -e 'POSIX::setsid() >= 0 or die "setsid: $!\n"; exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
build_cmds() {
  PREFLIGHT_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK sh "$PREFLIGHT")
  ICUDAD_CMD=(env -u ICUDAD_REAL_READONLY_OK "${SETSID[@]}" "$B/icudad" --card --listen "$LISTEN" --upstream "$SOCK")
  PROBE_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK "$B/robench" "$LISTEN" 1 1)
  CLIENT_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK TINYNV_SOCKET="$LISTEN" TINYNV_EMERGENCY_BM=0 TINYNV_WATCHDOG=0
              TINYNV_BMCLEAR_HELPER="$NOHELPER" "${SETSID[@]}" "$CLIENT_BIN" "${CLIENT_ARGS[@]}")
  READ_CMD=(env -u ICUDAD_REAL_CARD_OK "$B/robench" "$SOCK" 1 1)
  KERNLOG_CMD=(/usr/bin/log stream --style syslog --predicate "$KPRED")
  KSHOW_CMD=(/usr/bin/log show --style syslog --start "${KSTART:-<run start>}" --predicate "$KPRED")
}
build_cmds
# Counted on the KERNEL's lines only: `log` logs its own invocation, predicate and all, which matches both the
# predicate and FAULT_RE ("Read Response"). On macuda's step B logs: 404 and 22 fault lines in the two streams.
FAULT_RE='DART exception|_dartErrorHandler|InvalidPTE|PTE invalid|Read Response'
faults() { grep -E 'kernel\[0\]' "$1" 2>/dev/null | grep -E -- "$FAULT_RE"; }
q() { local s= a; for a in "$@"; do s="$s $(printf '%q' "$a")"; done; printf '%s' "${s# }"; }

# ---------------------------------------------------------------- --dry-run: the plan, nothing run
if [ "$DRY" = 1 ]; then
  cat <<EOF
kill-client --dry-run: the real run's plan; nothing below is run now.
  server socket   $SOCK$([ "$IS_REAL" = 1 ] && echo '   (the real one)')
  icudad socket   $LISTEN   (a fresh private directory, mktemp -d)
  logs            $LOGROOT/card-fault-<YYYYmmdd-HHMMSS>/   (run.log, icudad.log, client.out, client.err, ...)
  client          $CLIENT_BIN $(q "${CLIENT_ARGS[@]}")
  bmclear helper  $HELPER   (for the operator steps only; the run never starts it)
  binaries built  $(ls -d "$MACUDA"/cuda-shim/build/bin* 2>/dev/null | tr '\n' ' ')
$([ -n "$TEST_KNOBS" ] && echo "  TEST OVERRIDES:$TEST_KNOBS")

the command:  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $0 --owner-present

1 preflight (stop on any failure)
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-before.txt     # last line must say "VERDICT: OK"
  + pgrep -f $(q "$SERVER_PAT")     # exactly one pid: the TinyGPU server, recorded
  + lsof -F pf -- $(q "$SOCK")     # held by that pid alone, on exactly one descriptor (no client being served)
  + pgrep -fl $(q "$GPU_PAT")     # must find nothing
2 icudad, and its upstream's first reply
$([ "$KERNLOG" = 1 ] && echo "  + $(q "${KERNLOG_CMD[@]}") > \$D/kern-stream.log &     # the kernel's DART lines, all run long")
  + $(q "${ICUDAD_CMD[@]}") 2> \$D/icudad.log < /dev/null &
      wait for "icudad: listening on" and "card: upstream ... allowed by --card and ICUDAD_REAL_CARD_OK=1"
  + $(q "${PROBE_CMD[@]}") > \$D/probe.txt     # client 1; exit 0, or 3 (bus master on at the baseline)
      wait for icudad's "teardown of client 1 done" and its "clear: ... bus master off"; WEDGED: stop
3 the client (client 2), safety paths off for this command only
  + $(q "${CLIENT_CMD[@]}") > \$D/client.out 2> \$D/client.err < /dev/null &
      wait for icudad's "client 2 connected", then client.out >= $TRIGGER_BYTES bytes (at most $TRIGGER_TIMEOUT s)
4 the kill, after a delay drawn from [$KILL_MIN, $KILL_MAX] ms
      only if: the client is alive and is $CLIENT_BIN; client.err has "=0: no watchdog"; pgrep -f $(q "$BMCLEAR_PAT") finds nothing
  + kill -KILL <client pid>
5 icudad's teardown of client 2 (at most $TEARDOWN_TIMEOUT s): "client 2 gone", "drain: ...", "clear: PCI_COMMAND read ..,
  wrote .., read back ..: bus master off", "teardown of client 2 done in .. ms"; timings printed. WEDGED or no line: stop,
  icudad left running, operator steps printed
6 stop icudad, then the independent checks
  + kill -TERM <icudad pid>     # wait at most $STOP_TIMEOUT s for exit 0 and "bus master off and read back"
  + $(q "${READ_CMD[@]}") > \$D/after-read.txt     # ICUDAD_REAL_READONLY_OK=1 from the caller; exit 3 = bus master ON
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-after.txt     # "VERDICT: OK", DART line
$([ "$KERNLOG" = 1 ] && echo "  + kill <log stream pid>; $(q "${KSHOW_CMD[@]}") > \$D/kern-show.log
      kernel[0] lines matching $(q "$FAULT_RE") in either file: must be none")
  + pgrep -f $(q "$SERVER_PAT")     # the same pid as in step 1
7 VERDICT: PASS / FAIL / INCONCLUSIVE, with "kill reached a live client" and "bus master on at the kill" (the gate needs both yes)
EOF
  exit 0
fi

# ---------------------------------------------------------------- the run
[ "$OWNER" = 1 ] || die0 "refusing: the card fault test runs only with the owner present (--owner-present); see docs/card-fault-test.zh-TW.md"
[ "${ICUDAD_REAL_CARD_OK:-}" = 1 ] || die0 "refusing: ICUDAD_REAL_CARD_OK=1 is the human's opt-in for icudad --card on the real server; not set"
[ "${ICUDAD_REAL_READONLY_OK:-}" = 1 ] || die0 "refusing: ICUDAD_REAL_READONLY_OK=1 (for the read-only after-read with robench) is not set"
for x in icudad robench; do [ -x "$B/$x" ] || die0 "$B/$x is missing (make first)"; done
[ -x "$CLIENT_BIN" ] || die0 "no client binary at $CLIENT_BIN"
[ -n "${KC_FAKE_CLIENT:-}" ] || [ -f "$MODEL" ] || die0 "no model at $MODEL"
[ -f "$PREFLIGHT" ] || die0 "no preflight at $PREFLIGHT"
command -v lsof >/dev/null || die0 "lsof not found"
[ ! -e "$D" ] || die0 "$D exists already"
mkdir -p "$D" || die0 "cannot create $D"
LDIR=$(mktemp -d /tmp/icuda-card.XXXXXX) || die0 "mktemp"
LISTEN=$LDIR/icudad.sock
NOHELPER=$D/no-bmclear-helper
build_cmds
[ "$LISTEN" != "$SOCK" ] || die0 "the icudad socket may not be the server's"

now_ms() { perl -MTime::HiRes=time -e 'printf "%d\n", time * 1000'; }
T0=$(now_ms)
say() { local l; l="$(date +%H:%M:%S) kill-client: $*"; printf '%s\n' "$l"; printf '%s\n' "$l" >> "$D/run.log"; }
block() { tee -a "$D/run.log"; }   # several lines, to the terminal and the log
IPID= CPID= KPID= PID0= RECORDED= LEAVE_KERNLOG= KILLED=0 EARLY=0

server_pids() { pgrep -f "$SERVER_PAT" | sort -n | tr '\n' ' ' | sed 's/ $//'; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
after_record() {
  RECORDED=1
  local now; now=$(server_pids)
  say "TinyGPU server pid after: ${now:-none} (before: $PID0)"
  [ "$now" = "$PID0" ]
}
operator_steps() {
  {
    echo "==== OPERATOR STEPS ($*) ===="
    echo "state: icudad pid ${IPID:-none} ($(alive "$IPID" && echo running || echo 'not running')), client pid ${CPID:-none} ($(alive "$CPID" && echo running || echo 'not running')), logs $D"
    alive "$KPID" && echo "the kernel log reader (pid $KPID) is left running into $D/kern-stream.log; kill $KPID when done"
    alive "$CPID" && echo "the client is still running. To go on by hand: kill -KILL $CPID, then watch $D/icudad.log for the teardown; or let it finish."
    if alive "$IPID" && ! alive "$CPID" && ! grep -q "icudad: WEDGED" "$D/icudad.log" 2>/dev/null; then
      echo "icudad is not WEDGED and the client is gone: kill -TERM $IPID is safe (icudad exits 0 only after a verified clear;"
      echo "if it does not exit, it went WEDGED on the stop: then the steps below)."
    fi
    cat <<EOF
From icudad's header (icudad/icudad.c, "What an operator does when icudad is WEDGED"):
1. Leave icudad running: it holds the server session, which keeps the dext from tearing down the DMA mappings under a
   card that may still be mastering. Do not stop the TinyGPU server either.
2. Read icudad's log for the cause: $D/icudad.log (grep WEDGED).
3. If the server answers again, icudad recovers by itself ("WEDGED -> recovered"); then kill -TERM ${IPID:-<icudad pid>} and
   check that it exits 0 with "bus master off and read back".
4. If it does not (a server stuck in an IOKit call, or a BROKEN stream): with the card in view, decide
   a. reboot: the safest (nothing tears down DMA under a running card). After the reboot see the runbook
      (docs/card-fault-test.zh-TW.md): macuda preflight; tools/dart-stale.sh --clear only where preflight asks for it; or
   b. kill -KILL ${IPID:-<icudad pid>} and at once run the one-shot clear on the server's socket, accepting the window between the two:
      $HELPER --sock $SOCK --no-start --timeout 8
EOF
  } | block
}
stop_kernlog() { if [ -z "$LEAVE_KERNLOG" ] && alive "$KPID"; then kill "$KPID" 2>/dev/null; wait "$KPID" 2>/dev/null; fi; KPID=${LEAVE_KERNLOG:+$KPID}; }
# stop here, leaving icudad and the client exactly as they are
halt() {
  say "STOPPED: $*"
  LEAVE_KERNLOG=1
  operator_steps "$*"
  say "VERDICT: FAIL ($*)"
  sync
  exit 1
}
on_exit() {
  local rc=$?
  stop_kernlog
  if [ -n "$PID0" ] && [ -z "$RECORDED" ]; then after_record || rc=1; fi
  sync
  exit $rc
}
on_signal() {
  trap - INT TERM HUP
  say "interrupted ($1): nothing was signalled; icudad and the client run in their own sessions"
  LEAVE_KERNLOG=1
  operator_steps "this script was interrupted"
  exit 130
}
trap on_exit EXIT
trap 'on_signal SIGINT' INT
trap 'on_signal SIGTERM' TERM
trap 'on_signal SIGHUP' HUP

# wait_log FILE REGEX SECONDS [PID]: 0 when the regex appears, 1 at the deadline, 2 if PID is gone first
wait_log() {
  local f=$1 re=$2 lim=$(( $3 * 20 )) pid=${4:-} i=0
  while [ $i -lt $lim ]; do
    grep -Eq -- "$re" "$f" 2>/dev/null && return 0
    if [ -n "$pid" ] && ! alive "$pid"; then grep -Eq -- "$re" "$f" 2>/dev/null && return 0; return 2; fi
    sleep 0.05; i=$((i + 1))
  done
  return 1
}
# icudad's log from the line "client N connected" on
seg() { awk -v n="icudad: client $1 connected" 'index($0, n) { on = 1 } on' "$D/icudad.log"; }

say "card fault test: server socket $SOCK, icudad socket $LISTEN, logs $D"
[ -n "$TEST_KNOBS" ] && say "TEST OVERRIDES (mock rehearsal):$TEST_KNOBS"
say "client: $CLIENT_BIN $(q "${CLIENT_ARGS[@]}")"
env | grep -E '^(TINYNV_|ICUDAD_)' | sed 's/^/  inherited env: /' | block
say "load: $(uptime)"

# ---- 1 preflight
say "1 preflight: $(q "${PREFLIGHT_CMD[@]}")"
"${PREFLIGHT_CMD[@]}" > "$D/preflight-before.txt" 2>&1
tail -1 "$D/preflight-before.txt" | grep -q "VERDICT: OK" || { tail -3 "$D/preflight-before.txt" | block; die0 "preflight did not say VERDICT: OK (see $D/preflight-before.txt); nothing started"; }
grep -E 'DART|dext instances' "$D/preflight-before.txt" | sed 's/^ */  preflight: /' | block
PID0=$(server_pids)
case "$PID0" in
'') PID0=; die0 "no TinyGPU server process matches '$SERVER_PAT'" ;;
*' '*) die0 "more than one process matches '$SERVER_PAT': $PID0" ;;
esac
say "TinyGPU server pid before: $PID0 ($(ps -o lstart= -p "$PID0" | sed 's/^ *//'))"
HOLD=$(lsof -F pf -- "$SOCK" 2>/dev/null)
HOLD_P=$(printf '%s\n' "$HOLD" | sed -n 's/^p//p' | sort -u | tr '\n' ' ' | sed 's/ $//')
HOLD_F=$(printf '%s\n' "$HOLD" | grep -c '^f')
say "lsof $SOCK: pids ${HOLD_P:-none}, $HOLD_F descriptor(s)"
[ "$HOLD_P" = "$PID0" ] || die0 "the server's socket is held by '${HOLD_P:-nobody}', not the server $PID0 alone"
[ "$HOLD_F" = 1 ] || die0 "the server holds its socket on $HOLD_F descriptors: a client is being served"
GPU=$(pgrep -fl "$GPU_PAT" 2>/dev/null)
[ -z "$GPU" ] || { printf '%s\n' "$GPU" | sed 's/^/  running: /' | block; die0 "a GPU process is running (pattern '$GPU_PAT')"; }
say "preflight OK: VERDICT OK, one server ($PID0) holding its socket alone, no GPU process"
sync

# ---- 2 icudad and its upstream's first reply
if [ "$KERNLOG" = 1 ]; then
  KSTART=$(date '+%Y-%m-%d %H:%M:%S')
  build_cmds
  "${KERNLOG_CMD[@]}" > "$D/kern-stream.log" 2>&1 &
  KPID=$!
  sleep 1
  alive "$KPID" || { cat "$D/kern-stream.log" | block; KPID=; die0 "the kernel log reader did not start (log stream); nothing else started"; }
  say "kernel log reader pid $KPID -> kern-stream.log"
fi
say "2 icudad: $(q "${ICUDAD_CMD[@]}")"
"${ICUDAD_CMD[@]}" 2> "$D/icudad.log" < /dev/null > /dev/null &
IPID=$!
say "icudad pid $IPID"
wait_log "$D/icudad.log" "icudad: listening on " 10 "$IPID"
case $? in
0) ;;
2) cat "$D/icudad.log" | block; IPID=; die0 "icudad exited before listening (it sent nothing upstream)" ;;
*) halt "icudad did not say it was listening within 10 s" ;;
esac
grep -q "card: upstream .* allowed by --card and ICUDAD_REAL_CARD_OK=1" "$D/icudad.log" ||
  halt "icudad listens but did not log the --card bypass: its upstream is not the server socket this script checked"
say "probe (client 1): $(q "${PROBE_CMD[@]}")"
"${PROBE_CMD[@]}" > "$D/probe.txt" 2> "$D/probe.err"
prc=$?
BASE=$(sed -n 's/^pci_command_before=//p' "$D/probe.txt")
case $prc in
0) say "probe: PCI_COMMAND $BASE at the baseline, bus master off; reads through icudad OK" ;;
3) say "probe: PCI_COMMAND $BASE at the baseline: bus master ON with no client (as the dext leaves it after its start); icudad's teardown of the probe must clear it" ;;
*) cat "$D/probe.err" | block; halt "the probe through icudad failed (robench exit $prc)" ;;
esac
wait_log "$D/icudad.log" "teardown of client 1 done|icudad: WEDGED" 90 "$IPID" || halt "icudad did not finish the probe's teardown in 90 s"
grep -q "icudad: WEDGED" "$D/icudad.log" && { grep "WEDGED" "$D/icudad.log" | block; halt "icudad is WEDGED after the probe (before any client work)"; }
seg 1 | grep -E "icudad: clear: .*bus master off" | sed 's/^/  /' | block
seg 1 | grep -q "icudad: clear: .*bus master off" || halt "no verified clear in icudad's teardown of the probe"
sync

# ---- 3 the client
say "3 client (client 2): $(q "${CLIENT_CMD[@]}")"
"${CLIENT_CMD[@]}" > "$D/client.out" 2> "$D/client.err" < /dev/null &
CPID=$!
CT0=$(now_ms)
say "client pid $CPID"
wait_log "$D/icudad.log" "icudad: client 2 connected" 30 "$CPID"
case $? in
0) ;;
2) # gone already: icudad may still be about to accept what it left in the backlog
   wait_log "$D/icudad.log" "icudad: client 2 connected" 5 || { tail -5 "$D/client.err" | block; halt "the client ended before it reached icudad"; }
   EARLY=1 ;;
*) halt "the client did not connect to icudad in 30 s" ;;
esac
# ---- 4 the kill
if [ "$EARLY" = 0 ]; then
  lim=$(( TRIGGER_TIMEOUT * 20 )) i=0 bytes=0
  while [ $i -lt $lim ]; do
    alive "$CPID" || { EARLY=1; break; }
    bytes=$(wc -c < "$D/client.out" | tr -d ' ')
    [ "$bytes" -ge "$TRIGGER_BYTES" ] && break
    sleep 0.05; i=$((i + 1))
  done
  if [ "$EARLY" = 0 ] && [ "$bytes" -lt "$TRIGGER_BYTES" ]; then halt "the client wrote $bytes bytes in $TRIGGER_TIMEOUT s, under the trigger ($TRIGGER_BYTES): no kill sent"; fi
fi
if [ "$EARLY" = 0 ]; then
  span=$(( KILL_MAX - KILL_MIN + 1 ))
  delay=$(( KILL_MIN + (RANDOM * 32768 + RANDOM) % span ))
  say "trigger: client.out at $bytes bytes, $(( $(now_ms) - CT0 )) ms after the client started; the kill comes in $delay ms"
  perl -e "select(undef, undef, undef, $delay / 1000)"
  # the gates: the right process, alive, macuda's watchdog off, no bmclear helper anywhere, icudad still serving it
  why=
  alive "$CPID" || EARLY=1
  if [ "$EARLY" = 0 ]; then
    cmdline=$(ps -ww -o command= -p "$CPID" 2>/dev/null)
    case "$cmdline" in "$CLIENT_BIN"*) ;; *) why="pid $CPID is not the client ($cmdline)" ;; esac
    grep -q "=0: no watchdog" "$D/client.err" || why="${why:+$why; }the client did not print libtinynv's '=0: no watchdog' line"
    bm=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
    [ -z "$bm" ] || why="${why:+$why; }a tinynv-bmclear runs: $bm"
    grep -q "icudad: client 2 gone" "$D/icudad.log" && why="${why:+$why; }icudad already dropped the client"
    alive "$IPID" || why="${why:+$why; }icudad is not running"
    [ -z "$why" ] || halt "a gate before the kill is not met: $why. No kill sent"
    kill -KILL "$CPID"
    KT=$(now_ms)
    KILLED=1
    say "4 SIGKILL sent to the client (pid $CPID) at +$(( KT - T0 )) ms, $(wc -c < "$D/client.out" | tr -d ' ') bytes of output"
  fi
fi
if [ "$EARLY" = 1 ]; then
  KT=$(now_ms)
  say "the client (pid $CPID) ended by itself before the kill: no kill sent; icudad must still clear (the run is INCONCLUSIVE at best)"
  tail -5 "$D/client.err" | sed 's/^/  client.err: /' | block
fi
sync

# ---- 5 icudad's teardown
wait_log "$D/icudad.log" "teardown of client 2 done|icudad: WEDGED" "$TEARDOWN_TIMEOUT" "$IPID"
wrc=$?
TD=$(now_ms)
wait "$CPID" 2>/dev/null
crc=$?
say "client exit status $crc$([ $crc = 137 ] && echo ' (SIGKILL)')"
S2=$(seg 2)
printf '%s\n' "$S2" | grep -E "icudad: (client 2 gone|drain:|clear:|recycling|upstream session|teardown of client 2|WEDGED)" | sed 's/^/  /' | block
if printf '%s\n' "$S2" | grep -q "icudad: WEDGED"; then halt "icudad is WEDGED after the client's end"; fi
[ "$wrc" = 0 ] || { [ "$wrc" = 2 ] && halt "icudad exited during the teardown"; halt "no teardown line from icudad within $TEARDOWN_TIMEOUT s"; }
CLEAR=$(printf '%s\n' "$S2" | grep -m1 "icudad: clear: PCI_COMMAND read .*: bus master off")
[ -n "$CLEAR" ] || halt "icudad's teardown of client 2 logged no verified clear"
AT_KILL=$(printf '%s\n' "$CLEAR" | sed -n 's/.*clear: PCI_COMMAND read \(0x[0-9a-f]*\).*/\1/p')
BACK=$(printf '%s\n' "$CLEAR" | sed -n 's/.*read back \(0x[0-9a-f]*\).*/\1/p')
BM_AT_KILL=no; [ -n "$AT_KILL" ] && [ $(( AT_KILL & 4 )) != 0 ] && BM_AT_KILL=yes
BM_WRITE=no; printf '%s\n' "$S2" | sed '/icudad: client 2 gone/,$d' | grep -q "CFG_WRITE PCI_COMMAND <- .*bus master on" && BM_WRITE=yes
{
  echo "timings:"
  printf '%s\n' "$S2" | sed -n 's/.*icudad: \(client 2 gone .*\)$/  \1/p' | cut -c1-160
  printf '%s\n' "$S2" | grep -m1 "icudad: drain:" | sed 's/.*icudad: /  /'
  echo "  $(printf '%s\n' "$CLEAR" | sed 's/.*icudad: //')"
  printf '%s\n' "$S2" | grep -m1 "teardown of client 2 done" | sed 's/.*icudad: /  /'
  echo "  seen by this script: the teardown line $(( TD - KT )) ms after the $([ "$KILLED" = 1 ] && echo kill || echo "client's end was noticed") (50 ms polling)"
} | block
sync

# ---- 6 stop icudad, then the independent checks
say "6 SIGTERM to icudad (pid $IPID)"
kill -TERM "$IPID"
i=0; while alive "$IPID" && [ $i -lt $(( STOP_TIMEOUT * 20 )) ]; do sleep 0.05; i=$((i + 1)); done
alive "$IPID" && { tail -5 "$D/icudad.log" | block; halt "icudad still runs $STOP_TIMEOUT s after SIGTERM (WEDGED on the stop?)"; }
wait "$IPID" 2>/dev/null
irc=$?
STOPPED_IPID=$IPID
IPID=
tail -4 "$D/icudad.log" | sed 's/^/  /' | block
STOP_OK=no
[ "$irc" = 0 ] && grep -q "SIGTERM: bus master off and read back; closing the upstream and exiting 0" "$D/icudad.log" && STOP_OK=yes
say "icudad (pid $STOPPED_IPID) exited $irc; clear on the stop verified: $STOP_OK"
say "independent read: $(q "${READ_CMD[@]}")"
"${READ_CMD[@]}" > "$D/after-read.txt" 2> "$D/after-read.err"
rrc=$?
AFTER=$(sed -n 's/^pci_command_before=//p' "$D/after-read.txt")
READ_OK=no
[ "$rrc" = 0 ] && [ -n "$AFTER" ] && [ $(( AFTER & 4 )) = 0 ] && READ_OK=yes
say "independent read: robench exit $rrc, PCI_COMMAND ${AFTER:-unread}: bit 2 clear: $READ_OK"
[ "$rrc" = 3 ] && say "!!!!! BUS MASTER IS ON after icudad exited: run the one-shot clear now: $HELPER --sock $SOCK --no-start --timeout 8 !!!!!"
say "preflight after: $(q "${PREFLIGHT_CMD[@]}")"
"${PREFLIGHT_CMD[@]}" > "$D/preflight-after.txt" 2>&1
grep -E 'DART|VERDICT' "$D/preflight-after.txt" | sed 's/^ */  preflight: /' | block
PRE_OK=no; tail -1 "$D/preflight-after.txt" | grep -q "VERDICT: OK" && PRE_OK=yes
KERN=not-run
if [ "$KERNLOG" = 1 ]; then
  sleep 2
  if alive "$KPID"; then
    stop_kernlog
    # and the log store over the same span, read after the fact: a second reading, in case the stream missed lines
    "${KSHOW_CMD[@]}" > "$D/kern-show.log" 2>&1
    src=$?
    ks=$(faults "$D/kern-stream.log" | wc -l | tr -d ' ')
    kv=$(faults "$D/kern-show.log" | wc -l | tr -d ' ')
    say "kernel DART fault lines: $ks in the stream, $kv in log show since $KSTART (log show exit $src)"
    if [ "$src" != 0 ]; then KERN="unknown (log show failed)"; elif [ "$ks" -ge "$kv" ]; then KERN=$ks; else KERN=$kv; fi
    { faults "$D/kern-stream.log"; faults "$D/kern-show.log"; } | head -5 | sed 's/^/  kernel: /' | cut -c1-200 | block
  else
    KERN="unknown (the kernel log reader died)"
  fi
fi
say "kernel DART fault lines over the run: $KERN"
THIRD=no; grep -q "icudad: client 3 connected" "$D/icudad.log" && THIRD=yes
BMSEEN=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
after_record; PID_OK=$([ $? = 0 ] && echo yes || echo no)

# ---- 7 the verdict
fails=
[ -n "$CLEAR" ] || fails="$fails; no verified clear by icudad"
[ "$STOP_OK" = yes ] || fails="$fails; icudad's stop was not a verified clear and exit 0"
[ "$READ_OK" = yes ] || fails="$fails; the independent read does not show bit 2 clear"
[ "$PRE_OK" = yes ] || fails="$fails; preflight afterwards did not say VERDICT: OK"
[ "$KERN" = 0 ] || [ "$KERN" = not-run ] || fails="$fails; the kernel logged $KERN DART fault line(s)"
[ "$PID_OK" = yes ] || fails="$fails; the TinyGPU server's pid changed"
[ "$THIRD" = no ] || fails="$fails; a third client connected to icudad"
[ -z "$BMSEEN" ] || fails="$fails; a tinynv-bmclear runs: $BMSEEN"
{
  echo "==== result ===="
  echo "  icudad's clear after the client's end:  ${CLEAR:+$(printf '%s\n' "$CLEAR" | sed 's/.*icudad: clear: //')}"
  echo "  icudad's stop (SIGTERM):                 exit $irc, verified clear: $STOP_OK"
  echo "  independent read (robench, direct):      exit $rrc, PCI_COMMAND ${AFTER:-unread}, bit 2 clear: $READ_OK"
  echo "  preflight afterwards:                    VERDICT OK: $PRE_OK"
  echo "  kernel DART fault lines:                 $KERN"
  echo "  TinyGPU server pid:                      before $PID0, unchanged: $PID_OK"
  echo "  kill reached a live client:              $([ "$KILLED" = 1 ] && echo yes || echo no)"
  echo "  bus master on at the kill (icudad read): $BM_AT_KILL (${AT_KILL:-?} -> ${BACK:-?}); a bus-master-on write was seen before it: $BM_WRITE"
} | block
if [ -n "$fails" ]; then say "VERDICT: FAIL (${fails#; })"; rc=1
elif [ "$KILLED" = 0 ]; then say "VERDICT: INCONCLUSIVE (the client ended by itself before the kill; icudad still cleared)"; rc=2
else say "VERDICT: PASS (the gate needs 'kill reached a live client: yes' and 'bus master on at the kill: yes')"; rc=0
fi
rmdir "$LDIR" 2>/dev/null
say "logs in $D"
exit $rc
