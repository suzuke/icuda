#!/bin/bash
# The macuda baseline for the bench comparison (runbook: docs/bench.zh-TW.md). macuda's own llama-bench, straight on
# the TinyGPU server's socket with macuda's safety nets on (its watchdog and tinynv-bmclear), the same model and the same
# command that macuda's runner uses (tools/nv_shim_step.sh bench: -ngl 99 -p 256 -n 128 -r 3). With the owner present.
#
#   test/card/macuda-bench.sh --owner-present     run it (launches detached; prints the run directory and the watch command)
#   test/card/macuda-bench.sh --dry-run           print the plan; run nothing
#   options: --quiesce   after the bench, macuda's tools/nv_quiesce.sh (an FLR through tinygrad; see the runbook)
#
# What it does instead of `sh tools/nv_shim_step.sh A bench <model>`: the same preflight, binary and arguments, but
#   - it NEVER starts or kills TinyGPU.app: nv_shim_step runs tools/tinygpu-server.sh ensure, which starts a server when
#     none listens. Here no server (or more than one) is a refusal. (macuda's own in-process rescue keeps its default:
#     if the server died under a mastering card, macuda's tinynv-bmclear may start one to clear the card. That is its
#     safety net, left on, as asked; this script never runs TinyGPU.app itself.)
#   - the run is detached (double fork, setsid, SIGHUP ignored) with all output in <run dir>/run.log, so no tool timeout or
#     closed terminal can interrupt a GPU process (macuda README: do not interrupt one). Nothing here ever signals it.
#   - the environment is scrubbed (every TINYNV_*, TINYCUDART_*, TINYCUBLAS_*, MACUDA_*, ICUDA_*, ICUDAD_* unset, then
#     TINYNV_SOCKET set), as iCuda's side is (test/card/kill-client.sh --run-bench), so neither timing depends on what the
#     caller exported.
#   - after the run: no tinynv-bmclear left, iCuda's preflight again, the kernel's DART lines over the run, the server's
#     pid unchanged and its socket held by it alone again.
# The binary is llama-bench-null from the directory macuda's tools/pick-bin.sh picks for the card (MB_BIN overrides), not
# llama-bench-mc: -mc also carries Metal, so -ngl 99 with no -dev spreads the layers over CUDA0 and MTL0, and its CUDA
# graphs are off by default (macuda README, "Metal + CUDA in one process").
#
# Steps: 1 preflight VERDICT OK; exactly one TinyGPU server for the socket, holding it alone on one descriptor; no GPU
# process (the same pattern as kill-client.sh). 2 the binary: sm_86 code only (bin-sm.py), its libtinynv build id named.
# 3 the bench, its stdout to bench.out and stderr to bench.err. 4 the checks and the verdict: exit 0; the GA106 (sm_86)
# device line; no CPU fallback or VOID line (nv_shim_step's); one pp and one tg row, each 'mean ± sd'; no tinynv-bmclear
# left; preflight OK; no kernel DART fault line; the server pid unchanged. Exit 0 PASS, 1 FAIL or refused.
#
# Knobs: MB_BIN (binary directory), MB_MODEL, MB_P / MB_N / MB_R (256 / 128 / 3), MB_LOGROOT ($ICUDA_CARD_LOGS or ~/icuda-card-logs, then this worktree's name),
# MB_CLIENT_WAIT_S (600: how long the run waits for the bench before it stops waiting; it never kills it).
# TEST-ONLY, refused when the socket is the real one: MB_PREFLIGHT, MB_SERVER_PGREP, MB_GPU_PGREP, MB_KERNLOG=0, and
# MACUDA naming anything but ../macuda. MB_TEST_MODEL and MB_TEST_GIT_REPO are mock fixtures, refused on the real socket. Internal: MB_DETACHED, MB_RUN_DIR.
set -u

ARGS=("$@")
usage() { sed -n '6,8p' "$0" | sed 's/^# *//' >&2; exit "${1:-2}"; }
DRY=0 OWNER=0 FG=0 QUIESCE=0
for a in "$@"; do
  case $a in
  --dry-run) DRY=1 ;;
  --owner-present) OWNER=1 ;;
  --quiesce) QUIESCE=1 ;;
  --foreground) FG=1 ;;
  -h|--help) usage 0 ;;
  *) echo "macuda-bench: unknown argument $a" >&2; usage 2 ;;
  esac
done

HERE=$(cd "$(dirname "$0")/../.." && pwd)
SELF=$HERE/test/card/macuda-bench.sh
ICUDA_MODEL_NAME=$(sed -n 's/^ICUDA_MODEL_NAME=//p' "$HERE/toolchain/pins.env")
DEF_MACUDA=$(cd "$HERE/.." && pwd)/macuda
MACUDA=${MACUDA:-$DEF_MACUDA}
DETACHED=${MB_DETACHED:-0}
D= VERDICT_LINE=
die0() {
  echo "macuda-bench: $*" >&2
  VERDICT_LINE="VERDICT: REFUSED ($*)"
  [ "$DETACHED" != 1 ] && [ -n "$D" ] && [ -d "$D" ] && echo "$(date +%H:%M:%S) macuda-bench: REFUSED: $*" >> "$D/run.log"
  exit 1
}
if [ "$DETACHED" = 1 ] && [ -n "${MB_RUN_DIR:-}" ] && [ -d "$MB_RUN_DIR" ]; then
  echo $$ > "$MB_RUN_DIR/run.pid"
  trap 'rc=$?; printf "exit=%s\n%s\n" "$rc" "${VERDICT_LINE:-no verdict (see run.log)}" > "$MB_RUN_DIR/DONE"; sync; exit $rc' EXIT
  trap 'VERDICT_LINE="VERDICT: FAIL (STOPPED: interrupted; the bench, if started, runs in its own session and was not signalled)"; exit 130' INT TERM
fi
[ -n "${TMPDIR:-}" ] || die0 "TMPDIR is not set: the server's socket is \${TMPDIR}tinygpu.sock"
SOCK=${TMPDIR%/}/tinygpu.sock
canon_dir() { (cd "$1" 2>/dev/null && pwd -P) || printf '%s\n' "$1"; }
REAL_TMP=$(getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)
IS_REAL=0
if [ -n "$REAL_TMP" ] && [ "$(canon_dir "$(dirname "$SOCK")")" = "$(canon_dir "$REAL_TMP")" ]; then IS_REAL=1; fi
TEST_KNOBS=
for k in MB_PREFLIGHT MB_SERVER_PGREP MB_GPU_PGREP MB_KERNLOG MB_TEST_MODEL MB_TEST_GIT_REPO; do
  eval "v=\${$k-}"
  [ -n "$v" ] && TEST_KNOBS="$TEST_KNOBS $k=$v"
done
# On fake sockets a non-default path is only a label. Avoid probing the default sibling; on the real socket,
# retain canonical comparison for an existing alternate spelling of the same checkout. Dry runs only print a plan,
# so let them name an alternate checkout even when the displayed socket is the real one.
if [ "$MACUDA" != "$DEF_MACUDA" ]; then
  if [ "$IS_REAL" != 1 ] || [ ! -d "$MACUDA" ] || [ "$(canon_dir "$MACUDA")" != "$(canon_dir "$DEF_MACUDA")" ]; then
    if [ "$IS_REAL" != 1 ] || [ "$DRY" != 1 ]; then TEST_KNOBS="$TEST_KNOBS MACUDA=$MACUDA"; fi
  fi
fi
[ "$IS_REAL" = 1 ] && [ -n "$TEST_KNOBS" ] && die0 "refusing: test-only override(s)$TEST_KNOBS with the real server's socket $SOCK"
[ "$IS_REAL" = 1 ] && [ "$FG" = 1 ] && [ "$DETACHED" != 1 ] && die0 "refusing: --foreground with the real server's socket $SOCK (the real run always launches detached)"

PREFLIGHT=${MB_PREFLIGHT:-$HERE/tools/preflight.sh}
SERVER_PAT=${MB_SERVER_PGREP:-^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server $SOCK\$}
GPU_PAT=${MB_GPU_PGREP:-'(^|/)(llama-[a-z-]+|sd-cli[a-z-]*|test-backend-ops[a-z-]*|tinynv-bmclear|tinynv-smi|icudad|robench|tgbench)( |$)|nv_shim_step|tools/(serve|disagg-[a-z]+)\.sh|nvmini\.py|nv_e[0-9]_[a-z]+\.py|nv_quiesce'}
BMCLEAR_PAT='(^|/)tinynv-bmclear( |$)'
KERNLOG=${MB_KERNLOG:-1}
MODEL=${MB_TEST_MODEL:-${MB_MODEL:-$HERE/models/$ICUDA_MODEL_NAME}}
if [ "$DRY" = 0 ] && [ ! -f "$MODEL" ]; then
  die0 "no model at $MODEL; run bash $HERE/toolchain/fetch-model.sh (or set MB_MODEL)"
fi
P=${MB_P:-256} N=${MB_N:-128} R=${MB_R:-3}
WAIT_S=${MB_CLIENT_WAIT_S:-600}
for n in P N R WAIT_S; do eval "v=\$$n"; case $v in ''|*[!0-9]*) die0 "$n must be a whole number (got '$v')" ;; esac; done
LOGROOT=${MB_LOGROOT:-${ICUDA_CARD_LOGS:-$HOME/icuda-card-logs}/$(basename "$HERE")}   # one place for every worktree's card runs
if [ -n "${MB_BIN:-}" ]; then BIN=$MB_BIN
elif [ "$DRY" = 1 ]; then BIN="\$(sh $MACUDA/tools/pick-bin.sh)"
else BIN=$(sh "$MACUDA/tools/pick-bin.sh") || die0 "macuda's pick-bin.sh found no binaries for the connected card (set MB_BIN)"
fi
CLIENT_BIN=$BIN/llama-bench-null
BARGS=(-m "$MODEL" -ngl 99 -p "$P" -n "$N" -r "$R")
STAMP=$(date +%Y%m%d-%H%M%S)
if [ "$DETACHED" = 1 ] && [ -n "${MB_RUN_DIR:-}" ]; then D=$MB_RUN_DIR; else D=$LOGROOT/macuda-bench-$STAMP; fi
SETSID=(perl -MPOSIX -e 'POSIX::setsid() >= 0 or die "setsid: $!\n"; exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
DETACH=(perl -MPOSIX -e '$SIG{HUP} = "IGNORE"; my $p = fork; defined $p or die "fork: $!\n"; exit 0 if $p;
  POSIX::setsid() >= 0 or die "setsid: $!\n"; $p = fork; defined $p or die "fork: $!\n"; exit 0 if $p;
  exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
KPRED='eventMessage CONTAINS "DART" OR eventMessage CONTAINS "apciec" OR eventMessage CONTAINS "Read Response"'
FAULT_RE='DART exception|_dartErrorHandler|InvalidPTE|PTE invalid|Read Response'
KSTART=
build_cmds() {
  PREFLIGHT_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK sh "$PREFLIGHT")
  SCRUB=()
  for v in $(env | grep -Eo '^(TINYNV_|TINYCUDART_|TINYCUBLAS_|MACUDA_|ICUDA_|ICUDAD_)[A-Za-z0-9_]*=' | tr -d =); do SCRUB+=(-u "$v"); done
  BENCH_CMD=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_SOCKET="$SOCK" "${SETSID[@]}" "$CLIENT_BIN" "${BARGS[@]}")
  QUIESCE_CMD=(sh "$MACUDA/tools/nv_quiesce.sh")
  KERNLOG_CMD=(/usr/bin/log stream --style syslog --predicate "$KPRED")
  KSHOW_CMD=(/usr/bin/log show --style syslog --start "${KSTART:-<run start>}" --predicate "$KPRED")
}
build_cmds
faults() { grep -E 'kernel\[0\]' "$1" 2>/dev/null | grep -E -- "$FAULT_RE"; }
q() { local s= a; for a in "$@"; do s="$s $(printf '%q' "$a")"; done; printf '%s' "${s# }"; }
watch_cmd() { printf 'D=%s; i=0; while [ ! -s "$D/run.pid" ] && [ ! -f "$D/DONE" ] && [ $i -lt 120 ]; do sleep 1; i=$((i + 1)); done; while [ ! -f "$D/DONE" ] && kill -0 "$(cat "$D/run.pid" 2>/dev/null)" 2>/dev/null; do sleep 5; done; sleep 1; if [ -f "$D/DONE" ]; then cat "$D/DONE"; else echo "THE RUN DIED WITHOUT DONE: read run.log"; fi; tail -n 40 "$D/run.log" 2>/dev/null' "$(printf '%q' "$1")"; }

if [ "$DRY" = 1 ]; then
  cat <<EOF
macuda-bench --dry-run: the macuda baseline's plan; nothing below is run now.
  server socket   $SOCK$([ "$IS_REAL" = 1 ] && echo '   (the real one)')
  macuda          $MACUDA   (read only)
$([ ! -f "$MODEL" ] && echo "  REFUSED: model missing; run bash $HERE/toolchain/fetch-model.sh (or set MB_MODEL)")
  binary          $CLIENT_BIN   (macuda's bench binary; NOT llama-bench-mc, which also carries Metal)
  run directory   $LOGROOT/macuda-bench-<YYYYmmdd-HHMMSS>/   (run.log, run.pid, DONE, bench.out, bench.err, preflight-*.txt, kern-*.log)
$([ -n "$TEST_KNOBS" ] && echo "  TEST OVERRIDES:$TEST_KNOBS")

THE COMMAND (owner present; launches DETACHED and returns at once):
  $SELF --owner-present$([ "$QUIESCE" = 1 ] && echo ' --quiesce')
  + MB_DETACHED=1 MB_RUN_DIR=<run dir> $(q "${DETACH[@]}") bash $SELF <args> --foreground < /dev/null >> <run dir>/run.log 2>&1
  + watch: $(watch_cmd "<run dir>")

1 preflight (stop on any failure; nothing is started, TinyGPU.app is never started or killed)
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-before.txt     # last line must say "VERDICT: OK"
  + pgrep -f $(q "$SERVER_PAT")     # exactly one pid: the TinyGPU server, recorded (none: refused, not started)
  + lsof -F pf -- $(q "$SOCK")     # held by that pid alone, on exactly one descriptor
  + pgrep -fl $(q "$GPU_PAT")     # must find nothing
2 the binary
  + python3 $HERE/test/card/bin-sm.py $CLIENT_BIN     # sm=86 ... other_entries=0
  + strings -a $CLIENT_BIN, each 7-hex string that is a commit of $MACUDA     # its libtinynv build id, printed
3 the bench (macuda's nets on; environment scrubbed, then TINYNV_SOCKET only)
$([ "$KERNLOG" = 1 ] && echo "  + $(q "${KERNLOG_CMD[@]}") > \$D/kern-stream.log &     # the kernel's DART lines, all run long")
  + $(q "${BENCH_CMD[@]}") > \$D/bench.out 2> \$D/bench.err < /dev/null &
      waited for (at most $WAIT_S s; past that the run stops waiting and says so; the bench is NEVER signalled)
4 after it
  + pgrep -f $(q "$BMCLEAR_PAT")     # none left (waited for, as kill-client.sh does)
$([ "$QUIESCE" = 1 ] && echo "  + $(q "${QUIESCE_CMD[@]}") > \$D/quiesce.txt     # --quiesce: macuda's cold stop (FLR through tinygrad, APL_REMOTE_SOCK set by nvmini.py)")
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-after.txt     # "VERDICT: OK"
$([ "$KERNLOG" = 1 ] && echo "  + kill <log stream pid>; $(q "${KSHOW_CMD[@]}") > \$D/kern-show.log     # kernel[0] lines matching $(q "$FAULT_RE"): none")
  + pgrep -f $(q "$SERVER_PAT"); lsof -F pf -- $(q "$SOCK")     # the same pid as in step 1, holding its socket alone
5 VERDICT: PASS / FAIL (exit 0 / 1). PASS needs: bench exit 0; '[tinycudart] libtinynv build' line; 'Device 0: GA106
  (sm_86), compute capability 8.6'; none of 'failed to initialize CUDA', 'found 0 CUDA devices', 'no server on',
  'is already mapped', 'Connection refused'; exactly one pp$P and one tg$N row in bench.out, each 'mean ± sd'; and
  every check of step 4. pp$P and tg$N t/s are printed with their ±.
EOF
  [ -f "$MODEL" ] || exit 1
  exit 0
fi

[ "$OWNER" = 1 ] || die0 "refusing: the card runs only with the owner present (--owner-present); see docs/bench.zh-TW.md"
[ -x "$CLIENT_BIN" ] || die0 "no binary at $CLIENT_BIN"
[ -f "$PREFLIGHT" ] || die0 "no preflight at $PREFLIGHT"
command -v lsof >/dev/null || die0 "lsof not found"

if [ "$FG" = 0 ]; then
  [ ! -e "$D" ] || die0 "$D exists already"
  mkdir -p "$D" || die0 "cannot create $D"
  echo "$(date +%H:%M:%S) macuda-bench: launched detached by pid $$ (parent $PPID)" >> "$D/run.log"
  MB_DETACHED=1 MB_RUN_DIR="$D" "${DETACH[@]}" bash "$SELF" ${ARGS[@]+"${ARGS[@]}"} --foreground < /dev/null >> "$D/run.log" 2>&1 ||
    die0 "the detached start failed (see $D/run.log)"
  i=0; while [ ! -s "$D/run.pid" ] && [ $i -lt 600 ]; do sleep 0.05; i=$((i + 1)); done
  if [ ! -s "$D/run.pid" ]; then
    echo "macuda-bench: the detached run has not written $D/run.pid in 30 s. It MAY STILL BE STARTING: do not launch again." >&2
    echo "  watch: $(watch_cmd "$D")" >&2
    exit 3
  fi
  cat <<EOF
macuda-bench: running DETACHED, pid $(cat "$D/run.pid")
  run directory  $D
  log            $D/run.log
  done marker    $D/DONE
  watch:         $(watch_cmd "$D")
EOF
  exit 0
fi

# ---------------------------------------------------------------- the run (the detached child, or --foreground)
if [ "$DETACHED" != 1 ]; then [ ! -e "$D" ] || die0 "$D exists already"; mkdir -p "$D" || die0 "cannot create $D"; fi
say() { local l; l="$(date +%H:%M:%S) macuda-bench: $*"; printf '%s\n' "$l"; [ "$DETACHED" = 1 ] || printf '%s\n' "$l" >> "$D/run.log"; }
block() { if [ "$DETACHED" = 1 ]; then cat; else tee -a "$D/run.log"; fi; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
server_pids() { pgrep -f "$SERVER_PAT" | sort -n | tr '\n' ' ' | sed 's/ $//'; }
KPID= CPID=
stop_kernlog() { if alive "$KPID"; then kill "$KPID" 2>/dev/null; wait "$KPID" 2>/dev/null; fi; KPID=; }
[ "$DETACHED" = 1 ] || trap 'rc=$?; printf "exit=%s\n%s\n" "$rc" "${VERDICT_LINE:-no verdict (see run.log)}" > "$D/DONE"; exit $rc' EXIT
trap 'VERDICT_LINE="VERDICT: FAIL (STOPPED: interrupted; the bench (pid ${CPID:-none}) runs in its own session and was not signalled)"; say "$VERDICT_LINE"; exit 130' INT TERM HUP
echo $$ > "$D/run.pid"

say "macuda baseline: $CLIENT_BIN straight on $SOCK, macuda's nets on; logs $D"
[ -n "$TEST_KNOBS" ] && say "TEST OVERRIDES (mock rehearsal):$TEST_KNOBS"
env | grep -E '^(TINYNV_|TINYCUDART_|TINYCUBLAS_|MACUDA_)' | sed 's/^/  inherited env (scrubbed for the bench): /' | block
say "load before: $(uptime)"

# ---- 1 preflight
say "1 preflight: $(q "${PREFLIGHT_CMD[@]}")"
"${PREFLIGHT_CMD[@]}" > "$D/preflight-before.txt" 2>&1
tail -1 "$D/preflight-before.txt" | grep -q "VERDICT: OK" || { tail -3 "$D/preflight-before.txt" | block; die0 "preflight did not say VERDICT: OK (see $D/preflight-before.txt); nothing started"; }
PID0=$(server_pids)
case "$PID0" in
'') die0 "no TinyGPU server process matches '$SERVER_PAT' (this script never starts one)" ;;
*' '*) die0 "more than one process matches '$SERVER_PAT': $PID0" ;;
esac
say "TinyGPU server pid before: $PID0 ($(ps -o lstart= -p "$PID0" | sed 's/^ *//'))"
hold() { local h; h=$(lsof -F pf -- "$SOCK" 2>/dev/null); HOLD_P=$(printf '%s\n' "$h" | sed -n 's/^p//p' | sort -u | tr '\n' ' ' | sed 's/ $//'); HOLD_F=$(printf '%s\n' "$h" | grep -c '^f'); }
hold
[ "$HOLD_P" = "$PID0" ] || die0 "the server's socket is held by '${HOLD_P:-nobody}', not the server $PID0 alone"
[ "$HOLD_F" = 1 ] || die0 "the server holds its socket on $HOLD_F descriptors: a client is being served"
GPU=$(pgrep -fl "$GPU_PAT" 2>/dev/null)
[ -z "$GPU" ] || { printf '%s\n' "$GPU" | sed 's/^/  running: /' | block; die0 "a GPU process is running (pattern '$GPU_PAT')"; }
say "preflight OK: VERDICT OK, one server ($PID0) holding its socket alone, no GPU process"

# ---- 2 the binary
sm=$(python3 "$HERE/test/card/bin-sm.py" "$CLIENT_BIN" 2>&1)
case "$sm" in "sm=86 images="[1-9]*" other_entries=0") ;; *) die0 "refusing: $CLIENT_BIN is not sm_86 code only ($sm)" ;; esac
IDS=
for c in $(strings -a "$CLIENT_BIN" | grep -E '^[0-9a-f]{7,12}(-dirty)?$' | sort -u); do
  git -C "${MB_TEST_GIT_REPO:-$MACUDA}" cat-file -e "${c%-dirty}^{commit}" 2>/dev/null && IDS="$IDS $c"
done
IDS=${IDS# } DIRTY=
case "$IDS" in *-dirty*) DIRTY=' (DIRTY: built from uncommitted source)' ;; esac
say "2 binary: $sm; libtinynv build id(s) it carries that are macuda commits: ${IDS:-none}$DIRTY"

# ---- 3 the bench
if [ "$KERNLOG" = 1 ]; then
  KSTART=$(date '+%Y-%m-%d %H:%M:%S'); build_cmds
  "${KERNLOG_CMD[@]}" > "$D/kern-stream.log" 2>&1 &
  KPID=$!
  sleep 1
  alive "$KPID" || { KPID=; die0 "the kernel log reader did not start (log stream); nothing else started"; }
fi
say "3 bench: $(q "${BENCH_CMD[@]}")"
T0=$(date +%s)
"${BENCH_CMD[@]}" > "$D/bench.out" 2> "$D/bench.err" < /dev/null &
CPID=$!
say "bench pid $CPID"
i=0; while alive "$CPID" && [ $i -lt $(( WAIT_S * 20 )) ]; do sleep 0.05; i=$((i + 1)); done
if alive "$CPID"; then
  VERDICT_LINE="VERDICT: FAIL (STOPPED: the bench (pid $CPID) still runs after $WAIT_S s; it was NOT signalled)"
  say "$VERDICT_LINE"
  say "do not kill it (macuda README: never interrupt a running GPU process). Watch it: while kill -0 $CPID; do sleep 5; done; then run iCuda's preflight and check the server pid ($PID0)."
  stop_kernlog
  exit 1
fi
wait "$CPID"; crc=$?
say "the bench exited $crc after $(( $(date +%s) - T0 )) s"
grep -h -E 'libtinynv build|Device 0:|failed to initialize CUDA|found 0 CUDA' "$D/bench.err" | head -4 | sed 's/^/  bench: /' | block

# ---- 4 after it
sleep 3
i=0; while pgrep -f "$BMCLEAR_PAT" >/dev/null 2>&1 && [ $i -lt 2400 ]; do sleep 0.05; i=$((i + 1)); done
BMSEEN=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
if [ "$QUIESCE" = 1 ] && [ -z "$BMSEEN" ]; then
  say "4 --quiesce: $(q "${QUIESCE_CMD[@]}")"
  "${QUIESCE_CMD[@]}" > "$D/quiesce.txt" 2>&1
  say "quiesce exit $?: $(tail -2 "$D/quiesce.txt" | tr '\n' ' ')"
fi
say "preflight after: $(q "${PREFLIGHT_CMD[@]}")"
"${PREFLIGHT_CMD[@]}" > "$D/preflight-after.txt" 2>&1
grep -E 'DART|VERDICT' "$D/preflight-after.txt" | sed 's/^ */  preflight: /' | block
PRE_OK=no; tail -1 "$D/preflight-after.txt" | grep -q "VERDICT: OK" && PRE_OK=yes
KERN=not-run
if [ "$KERNLOG" = 1 ]; then
  sleep 2
  if alive "$KPID"; then
    stop_kernlog
    "${KSHOW_CMD[@]}" > "$D/kern-show.log" 2>&1; src=$?
    ks=$(faults "$D/kern-stream.log" | wc -l | tr -d ' '); kv=$(faults "$D/kern-show.log" | wc -l | tr -d ' ')
    if [ "$src" != 0 ]; then KERN="unknown (log show failed)"; elif [ "$ks" -ge "$kv" ]; then KERN=$ks; else KERN=$kv; fi
    { faults "$D/kern-stream.log"; faults "$D/kern-show.log"; } | head -5 | sed 's/^/  kernel: /' | cut -c1-200 | block
  else KERN="unknown (the kernel log reader died)"; fi
fi
PID1=$(server_pids); hold
say "TinyGPU server pid after: ${PID1:-none} (before: $PID0); socket held by ${HOLD_P:-nobody} on $HOLD_F descriptor(s)"

# ---- 5 the verdict
fails=
[ "$crc" = 0 ] || fails="$fails; the bench exited $crc, not 0"
CE="$D/bench.err" CO="$D/bench.out"
BUILD=$(grep -m1 '^\[tinycudart\] libtinynv build ' "$CE" 2>/dev/null)
[ -n "$BUILD" ] || fails="$fails; no '[tinycudart] libtinynv build' line"
DEV=$(grep -m1 -E '^ *Device 0: ' "$CE" 2>/dev/null | sed 's/^ *//')
case "$DEV" in "Device 0: GA106 (sm_86), compute capability 8.6, "*) ;; *) fails="$fails; the device is not the GA106 (sm_86) (${DEV:-none})" ;; esac
grep -q 'failed to initialize CUDA' "$CE" 2>/dev/null && fails="$fails; CUDA did not initialize (llama-bench ran on the CPU)"
v=$(grep -m1 -oE 'found 0 CUDA devices|no server on [^ ]*: [A-Za-z ]+|is already mapped|Connection refused' "$CE" "$CO" 2>/dev/null | head -1)
[ -z "$v" ] || fails="$fails; the run did not have the card ($v)"
rows() { awk -F'|' -v t="$1" 'NF >= 4 { x = $(NF - 2); gsub(/^ +| +$/, "", x); y = $(NF - 1); gsub(/^ +| +$/, "", y); if (x == t) print y }' "$CO" 2>/dev/null; }
PP=$(rows "pp$P") TG=$(rows "tg$N")
for r in "pp$P:$PP" "tg$N:$TG"; do
  t=${r%%:*} val=${r#*:}
  n=$(printf '%s' "$val" | grep -c .)
  if [ "$n" != 1 ]; then fails="$fails; $n '$t' row(s) in llama-bench's table, not 1"
  elif ! printf '%s\n' "$val" | grep -Eq '^[0-9]+(\.[0-9]+)? ± [0-9]+(\.[0-9]+)?$'; then fails="$fails; the '$t' row's t/s is '$val', not 'mean ± sd'"; fi
done
[ -z "$BMSEEN" ] || fails="$fails; a tinynv-bmclear runs: $BMSEEN"
[ "$PRE_OK" = yes ] || fails="$fails; preflight afterwards did not say VERDICT: OK"
[ "$KERN" = 0 ] || [ "$KERN" = not-run ] || fails="$fails; the kernel logged $KERN DART fault line(s)"
[ "$PID1" = "$PID0" ] || fails="$fails; the TinyGPU server's pid changed ($PID0 -> ${PID1:-none})"
[ "$HOLD_P" = "$PID0" ] && [ "$HOLD_F" = 1 ] || fails="$fails; the server's socket is not held by it alone afterwards (${HOLD_P:-nobody}, $HOLD_F descriptor(s))"
{
  echo "==== result: macuda baseline (macuda's llama-bench-null straight on the socket) ===="
  echo "  build:                     ${BUILD:-no build line}   (ids in the binary: ${IDS:-none})"
  echo "  device:                    ${DEV:-none}"
  echo "  command:                   $(basename "$CLIENT_BIN") ${BARGS[*]}"
  echo "  bench exit status:         $crc"
  echo "  pp$P t/s (mean ± sd, $R reps): ${PP:-none}"
  echo "  tg$N t/s (mean ± sd, $R reps): ${TG:-none}"
  echo "  tinynv-bmclear left:       ${BMSEEN:-none}"
  echo "  preflight afterwards:      VERDICT OK: $PRE_OK"
  echo "  kernel DART fault lines:   $KERN"
  echo "  TinyGPU server pid:        before $PID0, after ${PID1:-none}"
  echo "  load after:                $(uptime)"
  grep -E '^\|' "$CO" 2>/dev/null | sed 's/^/  table: /'
} | block
if [ -n "$fails" ]; then VERDICT_LINE="VERDICT: FAIL (${fails#; })"; rc=1
else VERDICT_LINE="VERDICT: PASS (macuda baseline: pp$P $PP t/s, tg$N $TG t/s on the GA106, libtinynv ${BUILD#\[tinycudart\] libtinynv build })"; rc=0; fi
say "$VERDICT_LINE"
say "logs in $D"
exit $rc
