#!/bin/bash
# The card fault test, roadmap 1a step (3), the gate before the first model on iCuda (docs/design.zh-TW.md, 已定案的決定;
# runbook: docs/card-fault-test.zh-TW.md). With the owner present, always. Two stages, in this order:
#
#   stage 1  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --no-kill
#            a clean iCuda-client boot and a short decode THROUGH icudad; icudad is the only safety owner; the
#            client exits by itself, icudad clears and reads back. The first full macuda session through icudad on
#            hardware: it must PASS before stage 2 runs.
#   stage 2  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present
#            the client SIGKILLed mid-decode; only icudad can clear.
#   first model  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --run-model
#            stage 1's run with iCuda's own llama-simple (build/first-model/sm_86/bin, linked by the pipeline)
#            as the client (runbook: docs/first-model.zh-TW.md). Only after both stages PASSed.
#   bench    ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --run-bench
#            the first model's run with iCuda's llama-bench (build/first-model/sm_86/bin): -ngl 99 -p 256 -n 128 -r 3, as macuda's
#            tools/nv_shim_step.sh bench runs it (runbook: docs/bench.zh-TW.md). Add --macuda-client for macuda's
#            llama-bench-null through icudad instead (the proxy's cost; not iCuda's build, and flagged so in the verdict).
#   record boot  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --record-boot
#            stage 1's run with iCuda's boot client (build/bootrec: a cold boot and the exit teardown, no model) as the
#            client, recorded by libicuda (ICUDA_RECORD=<run dir>/boot) for the offline replay (docs/boot-trace.zh-TW.md)

#   stage 3  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 ICUDA_BMCLEAR_REAL_OK=1 test/card/kill-client.sh --owner-present --kill-icudad
#            phase 1: icudad runs under icuda-supervise (as launchd/icudad.plist.in runs it) and icudad ITSELF is
#            SIGKILLed mid-decode, the client's safety nets off as in stage 2. The supervisor's one-shot clear must run at
#            once and read bus mastering back off. DART faults between icudad's death and that clear are EXPECTED (the
#            dext bug this phase works around); the gate is that none comes after it, no panic, the server unchanged.
#            Only after stage 2 PASSed, and only by the owner's decision (it triggers the dext bug on purpose).

#   test/card/kill-client.sh --dry-run [--no-kill|--kill-icudad|--run-model|--run-bench [--macuda-client]|--record-boot]
#
# THE LAUNCH DETACHES. By default the script checks what it can, creates the run directory, starts itself again fully
# detached (double fork, setsid, SIGHUP ignored, stdin /dev/null, all output appended to <run dir>/run.log), prints the
# run directory, the PID file and the watch command, and returns at once. A tool timeout, an Esc, a closed terminal or
# a killed process group of the caller then cannot take icudad down while the card is mastering. The run writes
# <run dir>/run.pid at its start and <run dir>/DONE (its exit status and verdict line) at its end, whatever the end.
# --foreground runs in the caller's process instead (the mock rehearsal).
#
# Both variables are the human's opt-in and the script sets neither: icudad gets ICUDAD_REAL_CARD_OK (not the read-only
# one), robench's direct read gets ICUDAD_REAL_READONLY_OK (not the card one), the client and preflight get neither.
#
# THE STEPS
#   1 preflight: iCuda's tools/preflight.sh says VERDICT OK; lsof shows the server's socket held by the server alone,
#     on exactly one descriptor (its listening socket; a client queued behind the server shows nowhere, which is why
#     step 2's probe has a deadline); no GPU process runs (GPU_PAT); exactly one TinyGPU server process for this socket,
#     its pid recorded.
#   2 icudad --card on the server's socket, listening on a private /tmp socket. Then robench (reads only) through icudad
#     as client 1: the upstream's first reply, a PCI_COMMAND baseline, and one clear by icudad with nothing mapped.
#   3 the client, as client 2: iCuda's own llama-simple on qwen2.5-0.5b, -ngl 99 (the workload of macuda's step B,
#     logs/stepB-20261119-122456: a server killed mid-decode drew DART faults within 52 ms, so decode keeps DMA busy).
#     Both stages: TINYNV_SOCKET=icudad's socket and TINYGPU_APP=/nonexistent/... . The latter is the one override in
#     stage 1, and it turns no safety net off: libtinynv's watchdog and rescue clear through the client's socket, which
#     is icudad's, and the "server pid" they watch is icudad's; if icudad went away under an armed client, their
#     tinynv-bmclear (started without --no-start) would unlink icudad's socket and start TinyGPU.app on it, a second
#     server beside the real one. With TINYGPU_APP pointing at nothing, start_server fails at access() and the clear
#     says so (tinynv_bmclear.c:285; macuda's own tests set it the same way, libtinynv/Makefile:225).
#     Both stages scrub the caller's driver variables and set TINYNV_FW_DIR and TINYNV_SOCKET explicitly. Stage 1 uses
#     -n 128; stage 2 uses -n 8000. The legacy libtinynv safety switches are also forced off in stage 2, though iCuda's
#     own client contains no watchdog or bmclear helper.
#   4 stage 1: wait for the client to exit (0 expected); once its output passes TRIGGER_BYTES the pairing below is
#     checked and logged, not gated on ("pairing for stage 2 would hold: yes/no"), and any tinynv-bmclear of macuda's
#     (its watchdog may clear through icudad as one more client) must be gone before icudad is stopped. Stage 2: once client.out passes TRIGGER_BYTES, after a delay
#     drawn from [KILL_MIN_MS, KILL_MAX_MS], SIGKILL - only if the client is alive, is the binary started here, printed
#     no tinynv-bmclear runs, icudad still serves it, and the sockets pair as they
#     must (lsof -a -U -p): (a) the client's only unix socket is paired with an icudad descriptor on icudad's listen
#     socket; (b) no client socket is on, or paired with, the server's socket (each points at icudad or at the client
#     itself); (c) the server holds its listen socket plus exactly one connection, paired with icudad's one upstream.
#     A socket into a shared sink (a datagram receiver many sockets point at, such as /var/run/syslog) is no channel to
#     the server's stream socket; it is left out of the three and logged.
#   5 icudad's teardown of client 2: drain, then PCI_COMMAND read, written with bit 2 clear, read back; or WEDGED.
#   6 SIGTERM to icudad (it clears once more and exits 0). Only after it has exited: robench straight on the server's
#     socket (INT, TERM and HUP ignored, so no signal can cut it mid-reply; exit 3 = bus master on), iCuda's preflight
#     again, the kernel's DART lines over the run (kernel[0] only; log stream and log show, the larger count).
#   7 the verdict. Both stages need: a verified clear by icudad for client 2, a verified clear on the stop and exit 0,
#     bit 2 clear in the direct read, preflight OK, no kernel DART fault line, the server's pid unchanged, no
#     tinynv-bmclear left. Stage 1 also: the client exited 0, and for PASS a bus-master-on write by it went through
#     icudad (else INCONCLUSIVE: the card was not used). Stage 2 also: no client 3; and for PASS, beyond those, the
#     kill was sent (kill -KILL succeeded), the client died of it (exit 137), and bus mastering was ON when icudad read
#     it. A run that misses only those is INCONCLUSIVE, to be rerun. --record-boot also: the trace complete and checked,
#     and its replay (test_dev, offline) exiting 0 with 'all checks passed' and 0 divergences; a replay that diverges,
#     fails a check or is cut by its alarm is a FAIL (the trace is kept: the fix is offline, and the same trace is
#     replayed again with ICUDA_TRACE). Exit 0 PASS, 1 FAIL or stopped, 2 INCONCLUSIVE.
#   STAGE 3 differs from step 2 on: 2 the supervisor (its clear first must exit 0, then icudad --card --confirm-start,
#     whose pid it logs). 4 the gates of stage 2 plus: the supervisor alive and icudad its child; then SIGKILL to icudad,
#     not the client. 5 the supervisor's clear: it must exit 1 ("read bus master back off"), its clear's first read is
#     the bus master state at the kill. The client lost its server: it exits by itself, or is SIGKILLed after 15 s (its
#     only socket was icudad's). Kernel fault timestamps are compared with the second containing the kill. 6 no SIGTERM
#     (nothing of icudad's is left); the direct read, preflight, the kernel's lines. 7 PASS needs: the supervisor's verified clear,
#     no DART fault line in the stream from the kill's second nor in log show from it, the read, preflight, the server's
#     pid, no tinynv-bmclear; INCONCLUSIVE when the kill did not reach icudad or bus mastering was off at the clear.
#     Fault lines before the kill also fail: they cannot have been caused by the later kill.
#
# NEVER BLIND: on anything unexpected (icudad WEDGED, a step past its deadline, icudad still up after SIGTERM, a gate
# before the kill not met, an interrupt) nothing is killed or closed: the operator steps are printed with the pids and
# the script stops. A WEDGED icudad is left running. If icudad itself is gone while the card may be mastering, the
# steps say so and give the one-shot clear to run at once. icudad and the client run in sessions of their own. The
# traps signal nothing but the kernel-log reader this script started.
#
# Knobs (environment). Tuning, allowed on the real run: KC_TRIGGER_BYTES (400), KC_KILL_MIN_MS (1000), KC_KILL_MAX_MS
# (4000), KC_TRIGGER_TIMEOUT_S (180), KC_CLIENT_TIMEOUT_S (300, stage 1), KC_TEARDOWN_TIMEOUT_S (120, above icudad's
# drain + 3 x clear + reconnect), KC_STOP_TIMEOUT_S (120), KC_BIN (default: build/first-model/sm_86/bin), KC_MODEL,
# KC_TOKENS (8000; stage 1 128; --run-model 32), KC_BENCH_P / KC_BENCH_N / KC_BENCH_R (--run-bench: 256 / 128 / 3),
# KC_LOGROOT (default $ICUDA_CARD_LOGS or ~/icuda-card-logs, then this worktree's name), ICUDAD_*_MS (icudad's).
# TEST-ONLY, refused when the server socket is the real one: KC_PREFLIGHT, KC_SERVER_PGREP, KC_GPU_PGREP,
# KC_FAKE_CLIENT (run in place of llama-simple, KC_FAKE_MODE its argument), KC_FAKE_REPLAY (--record-boot: run in
# place of test_dev, given the trace's prefix), KC_KERNLOG, KC_KERNLOG_CMD; and MACUDA or ICUDA_BUILD
# naming anything but the default (../macuda, build/). KC_TEST_FW_DIR and KC_TEST_MODEL are mock fixtures, refused on the real socket. Internal: KC_DETACHED, KC_RUN_DIR (the detached run's).
set -u

ARGS=("$@")
usage() { sed -n '5,32p' "$0" | sed 's/^# *//' >&2; exit "${1:-2}"; }
DRY=0 OWNER=0 FG=0 NOKILL=0 RUNMODEL=0 RUNBENCH=0 MCCLIENT=0 RECBOOT=0 KICUDAD=0
for a in "$@"; do
  case $a in
  --dry-run) DRY=1 ;;
  --owner-present) OWNER=1 ;;
  --foreground) FG=1 ;;
  --no-kill) NOKILL=1 ;;
  --run-model) RUNMODEL=1 NOKILL=1 ;;
  --run-bench) RUNBENCH=1 NOKILL=1 ;;
  --record-boot) RECBOOT=1 NOKILL=1 ;;
  --macuda-client) MCCLIENT=1 ;;
  --kill-icudad) KICUDAD=1 ;;
  -h|--help) usage 0 ;;
  *) echo "kill-client: unknown argument $a" >&2; usage 2 ;;
  esac
done
if [ "$MCCLIENT" = 1 ] && [ "$RUNBENCH" = 0 ]; then echo "kill-client: --macuda-client goes with --run-bench only" >&2; usage 2; fi
if [ $((RUNMODEL + RUNBENCH + RECBOOT)) -gt 1 ]; then echo "kill-client: --run-model, --run-bench and --record-boot are separate runs; pick one" >&2; usage 2; fi
# Every mode now uses iCuda's own binary except the explicit --run-bench --macuda-client opt-in. Own binaries get the
# firmware, build-id, sm_86, scrubbed-environment and RTX 3060 checks; bootrec carries no CUDA image but is still card-specific.
ICLIENT=1; [ "$MCCLIENT" = 1 ] && ICLIENT=0
CARDCHK=$ICLIENT

[ "$NOKILL$KICUDAD" != 11 ] || { echo "kill-client: --no-kill and --kill-icudad are two different stages" >&2; usage 2; }
HERE=$(cd "$(dirname "$0")/../.." && pwd)
SELF=$HERE/test/card/kill-client.sh
ICUDA_MODEL_NAME=$(sed -n 's/^ICUDA_MODEL_NAME=//p' "$HERE/toolchain/pins.env")
DEF_B=$HERE/build
DEF_MACUDA=$(cd "$HERE/.." && pwd)/macuda
B=${ICUDA_BUILD:-$DEF_B}
MACUDA=${MACUDA:-$DEF_MACUDA}
DETACHED=${KC_DETACHED:-0}
D= VERDICT_LINE=
# a refusal before icudad was started: on stderr (the detached run's is run.log), into run.log in the foreground, and
# into DONE through on_exit once that trap is set
die0() {
  echo "kill-client: $*" >&2
  VERDICT_LINE="VERDICT: REFUSED ($*)"
  [ "$DETACHED" != 1 ] && [ -n "$D" ] && [ -d "$D" ] && echo "$(date +%H:%M:%S) kill-client: REFUSED: $*" >> "$D/run.log"
  exit 1
}
# THE DETACHED CHILD, FROM ITS FIRST LINE: run.pid at once, and DONE at every exit (the reason in VERDICT_LINE), so the
# watch command and the operator always have both. on_exit takes over below, once the run's own state exists. Nothing
# has been started yet here, so an INT or TERM simply ends it (HUP is ignored from the launch).
if [ "$DETACHED" = 1 ] && [ -n "${KC_RUN_DIR:-}" ] && [ -d "$KC_RUN_DIR" ]; then
  echo $$ > "$KC_RUN_DIR/run.pid"
  early_done() { local rc=$?; printf 'exit=%s\n%s\n' "$rc" "${VERDICT_LINE:-no verdict (see run.log)}" > "$KC_RUN_DIR/DONE"; sync; exit $rc; }
  trap early_done EXIT
  trap 'VERDICT_LINE="VERDICT: FAIL (STOPPED: interrupted before anything was started)"; exit 130' INT TERM
fi
[ -n "${TMPDIR:-}" ] || die0 "TMPDIR is not set: the server's socket is \${TMPDIR}tinygpu.sock"
SOCK=${TMPDIR%/}/tinygpu.sock

# Is SOCK the real server's socket (the user's Darwin temp dir, whatever TMPDIR says)? Test-only knobs are refused then.
canon_dir() { (cd "$1" 2>/dev/null && pwd -P) || printf '%s\n' "$1"; }
# Ask confstr for the account's real directory. env -u TMPDIR is harmless (getconf ignores TMPDIR) and makes the
# intended source explicit. Failure must close the gate, never turn the real socket into a test socket.
REAL_TMP=$(env -u TMPDIR getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)
[ -n "$REAL_TMP" ] || die0 "cannot determine the real Darwin temp directory (getconf DARWIN_USER_TEMP_DIR failed)"
IS_REAL=0
if [ -n "$REAL_TMP" ] && [ "$(canon_dir "$(dirname "$SOCK")")" = "$(canon_dir "$REAL_TMP")" ]; then IS_REAL=1; fi
TEST_KNOBS=
for k in KC_PREFLIGHT KC_SERVER_PGREP KC_GPU_PGREP KC_FAKE_CLIENT KC_FAKE_MODE KC_FAKE_REPLAY KC_TEST_FW_DIR KC_TEST_MODEL KC_TEST_MODEL_DEST ICUDA_TEST_MODEL_URL ICUDA_TEST_MODEL_SHA256 ICUDA_TEST_MODEL_SIZE KC_KERNLOG KC_KERNLOG_CMD; do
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
[ "$(canon_dir "$B")" = "$(canon_dir "$DEF_B")" ] || TEST_KNOBS="$TEST_KNOBS ICUDA_BUILD=$B"
if [ "$IS_REAL" = 1 ] && [ -n "$TEST_KNOBS" ]; then
  die0 "refusing: test-only override(s)$TEST_KNOBS with the real server's socket $SOCK"
fi
# the real run is never attached to the caller: --foreground there is the detached child's alone
if [ "$IS_REAL" = 1 ] && [ "$FG" = 1 ] && [ "$DETACHED" != 1 ]; then
  die0 "refusing: --foreground with the real server's socket $SOCK; the real run always launches detached (drop --foreground)"
fi

PREFLIGHT=${KC_PREFLIGHT:-$HERE/tools/preflight.sh}
SERVER_PAT=${KC_SERVER_PGREP:-^/Applications/TinyGPU\.app/Contents/MacOS/TinyGPU server $SOCK\$}
GPU_PAT=${KC_GPU_PGREP:-'(^|/)(llama-[a-z-]+|sd-cli[a-z-]*|test-backend-ops[a-z-]*|tinynv-bmclear|tinynv-smi|icudad|icuda-supervise|icuda-bmclear|robench|tgbench)( |$)|nv_shim_step|tools/(serve|disagg-[a-z]+)\.sh|nvmini\.py|nv_e[0-9]_[a-z]+\.py|nv_quiesce'}
BMCLEAR_PAT='(^|/)tinynv-bmclear( |$)'
TRIGGER_BYTES=${KC_TRIGGER_BYTES:-400}
KILL_MIN=${KC_KILL_MIN_MS:-1000}
KILL_MAX=${KC_KILL_MAX_MS:-4000}
TRIGGER_TIMEOUT=${KC_TRIGGER_TIMEOUT_S:-180}
CLIENT_TIMEOUT=${KC_CLIENT_TIMEOUT_S:-300}
TEARDOWN_TIMEOUT=${KC_TEARDOWN_TIMEOUT_S:-120}
STOP_TIMEOUT=${KC_STOP_TIMEOUT_S:-120}
KERNLOG=${KC_KERNLOG:-1}
TOKENS_KILL=${KC_TOKENS:-8000}
TOKENS_NOKILL=${KC_TOKENS:-128}
[ "$RUNMODEL" = 1 ] && TOKENS_NOKILL=${KC_TOKENS:-32}
# --run-bench: macuda's own bench parameters (tools/nv_shim_step.sh bench: -ngl 99 -p 256 -n <n=128> -r 3), so the two
# sides are the same command; the knobs exist for a rehearsal, and the doc's comparison assumes the defaults
BENCH_P=${KC_BENCH_P:-256}
BENCH_N=${KC_BENCH_N:-128}
BENCH_R=${KC_BENCH_R:-3}
MODEL_DEST=${KC_TEST_MODEL_DEST:-$HERE/models}
MODEL_EXPLICIT=0
if [ -n "${KC_TEST_MODEL:-}" ]; then MODEL=$KC_TEST_MODEL
elif [ -n "${KC_MODEL:-}" ]; then MODEL=$KC_MODEL; MODEL_EXPLICIT=1
else MODEL=$MODEL_DEST/$ICUDA_MODEL_NAME
fi
FETCH_MODEL_CMD=(bash "$HERE/toolchain/fetch-model.sh" --dest "$MODEL_DEST")
if [ "$DRY" = 0 ] && [ "$RECBOOT" = 0 ]; then
  if [ "$MODEL_EXPLICIT" = 1 ]; then
    [ -f "$MODEL" ] || die0 "no model at $MODEL (explicit KC_MODEL is never downloaded); omit KC_MODEL to use the pinned default $HERE/models/$ICUDA_MODEL_NAME"
  fi
fi
PROMPT="Write a very long, detailed history of the Thunderbolt bus, chapter by chapter."
# --run-model: a prompt with one right answer, so a human can call the output coherent at a glance; llama-simple
# samples greedily, and the same binary with no card (the CPU reference, step 1) shows what to expect
[ "$RUNMODEL" = 1 ] && PROMPT="The capital of France is"
# the GSP firmware iCuda boots the card with: macuda's pinned images (libicuda checks each against its sha256 pin and
# bakes in no default directory; test_fw passed on this directory with ICUDA_FW_DIR)
FWDIR=${KC_TEST_FW_DIR:-${ICUDA_FW_DIR:-$HERE/build/firmware}}
# --run-model: the build the client must be (the shim prints libicuda's id at init, the Makefile bakes `git describe`
# of this tree into it), and the card it must run on. The binaries are linked for sm_86 only, so the card must be an
# sm_86 3060: its PCI device id (robench's vendor_device through icudad, step 2) names the chip, and the shim's device
# line must name that chip ("Device 0: GA106 (sm_86), compute capability 8.6, ...", tinynv.c props).
EXPECT_BUILD="icuda $(git -C "$HERE" describe --always --dirty --abbrev=12 2>/dev/null || echo nogit)"
chip_of() {   # vendor_device (0xDDDDVVVV) -> the chip of an RTX 3060, or nothing
  case $1 in 0x250310de|0x250410de|0x254410de) echo GA106 ;; 0x248710de) echo GA104 ;; esac
}
LOGROOT=${KC_LOGROOT:-${ICUDA_CARD_LOGS:-$HOME/icuda-card-logs}/$(basename "$HERE")}   # one place for every worktree's card runs
for n in TRIGGER_BYTES KILL_MIN KILL_MAX TRIGGER_TIMEOUT CLIENT_TIMEOUT TEARDOWN_TIMEOUT STOP_TIMEOUT TOKENS_KILL TOKENS_NOKILL BENCH_P BENCH_N BENCH_R; do
  eval "v=\$$n"
  case $v in ''|*[!0-9]*) die0 "$n must be a whole number (got '$v')" ;; esac
done
[ "$KILL_MIN" -le "$KILL_MAX" ] || die0 "KC_KILL_MIN_MS ($KILL_MIN) is above KC_KILL_MAX_MS ($KILL_MAX)"
[ "$KILL_MAX" -le 600000 ] || die0 "KC_KILL_MAX_MS above 600000"
# icudad's teardown of a client takes at most drain + 3 x clear + reconnect (icudad.c header): wait longer
ms_env() { eval "v=\${$1:-}"; case $v in ''|*[!0-9]*) echo "$2" ;; *) echo "$v" ;; esac; }
WORST_S=$(( ( $(ms_env ICUDAD_DRAIN_MS 30000) + 3 * $(ms_env ICUDAD_CLEAR_MS 5000) + $(ms_env ICUDAD_RECONNECT_MS 10000) ) / 1000 + 10 ))
[ "$TEARDOWN_TIMEOUT" -ge "$WORST_S" ] || die0 "KC_TEARDOWN_TIMEOUT_S=$TEARDOWN_TIMEOUT is under icudad's worst teardown plus 10 s ($WORST_S s)"

# Pasteable commands printed for a missing own client, from a fresh clone: headers, the pinned llama.cpp, the
# libraries, then the pipeline. Every path consumed by pipeline.sh is absolute.
PIPELINE_CMD="ICUDA_OUT=$HERE/build/first-model ICUDA_LIB_DIR=$HERE/build/sm86 nice -n 19 bash $HERE/toolchain/pipeline.sh --arch sm_86 --llama $HERE/third_party/llama.cpp --jobs 2"
CLIENT_BUILD_HINT="bash $HERE/toolchain/fetch-cuda-headers.sh; bash $HERE/toolchain/build-cubins.sh --install; bash $HERE/toolchain/fetch-llama.sh [--from LOCAL_LLAMA_CLONE]; make -j2 B=build/sm86 SHIM_ARCH=sm_86 build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a; $PIPELINE_CMD"
BOOTREC_BUILD_HINT="make -j2 build/bootrec build/drv/test_dev"
CLIENT_MISSING=0 MISSING_HINT=
# the client: iCuda's own llama-simple, or (mock rehearsal) the fake client. macuda remains an explicit bench opt-in.
if [ -n "${KC_FAKE_CLIENT:-}" ]; then
  CLIENT_BIN=$KC_FAKE_CLIENT
  ARGS_KILL=("${KC_FAKE_MODE:-dma}")
  ARGS_NOKILL=("${KC_FAKE_MODE:-finish}")
else
  if [ -n "${KC_BIN:-}" ]; then BIN=$KC_BIN
  elif [ "$RECBOOT" = 1 ]; then BIN=$B
  elif [ "$RUNMODEL" = 1 ]; then BIN=$B/first-model/sm_86/bin
  elif [ "$ICLIENT" = 1 ]; then BIN=$B/first-model/sm_86/bin
  elif [ "$MCCLIENT" = 1 ] && [ "$DRY" = 1 ]; then BIN="\$(sh $MACUDA/tools/pick-bin.sh)"
  elif [ "$MCCLIENT" = 1 ]; then BIN=$(sh "$MACUDA/tools/pick-bin.sh") || die0 "macuda's pick-bin.sh found no binaries for the connected card (set KC_BIN)"
  else BIN=$B/first-model/sm_86/bin
  fi
  CLIENT_BIN=$BIN/llama-simple
  ARGS_KILL=(-m "$MODEL" -ngl 99 -n "$TOKENS_KILL" "$PROMPT")
  ARGS_NOKILL=(-m "$MODEL" -ngl 99 -n "$TOKENS_NOKILL" "$PROMPT")
  if [ "$RECBOOT" = 1 ]; then CLIENT_BIN=$BIN/bootrec; ARGS_NOKILL=(); fi
  if [ "$RUNBENCH" = 1 ]; then
    # macuda's bench binary is llama-bench-null (nv_shim_step.sh bench), not llama-bench-mc: the -mc build also carries
    # Metal, so -ngl 99 with no -dev would spread the layers over CUDA0 and MTL0, and it has CUDA graphs off by default
    CLIENT_BIN=$BIN/llama-bench
    [ "$MCCLIENT" = 1 ] && CLIENT_BIN=$BIN/llama-bench-null
    ARGS_NOKILL=(-m "$MODEL" -ngl 99 -p "$BENCH_P" -n "$BENCH_N" -r "$BENCH_R")
  fi
  if [ "$MCCLIENT" != 1 ] && [ ! -x "$CLIENT_BIN" ]; then
    CLIENT_MISSING=1
    if [ "$RECBOOT" = 1 ]; then MISSING_HINT=$BOOTREC_BUILD_HINT; else MISSING_HINT=$CLIENT_BUILD_HINT; fi
    [ "$DRY" = 1 ] || die0 "iCuda's own client is missing at $CLIENT_BIN; build it from $HERE with: $MISSING_HINT"
  fi
fi
HELPER=$B/icuda-bmclear
ONESHOT="ICUDA_BMCLEAR_REAL_OK=1 $(printf '%q' "$HELPER") --sock $(printf '%q' "$SOCK")"
if [ "$RUNBENCH" = 1 ] && [ "$MCCLIENT" = 1 ]; then STAGE="bench, MACUDA'S BINARY through icudad (--run-bench --macuda-client: macuda's llama-bench-null, its safety nets on; measures the proxy's cost, NOT iCuda's build)"
elif [ "$RUNBENCH" = 1 ]; then STAGE="bench (--run-bench: iCuda's own llama-bench through icudad; no in-process safety net, icudad alone clears)"
elif [ "$RECBOOT" = 1 ]; then STAGE="record boot (--record-boot: iCuda's bootrec through icudad, a cold boot recorded by libicuda for the offline replay; no in-process safety net, icudad alone clears)"
elif [ "$RUNMODEL" = 1 ]; then STAGE="first model (--run-model: iCuda's own llama-simple through icudad; no in-process safety net, icudad alone clears)"
elif [ "$NOKILL" = 1 ]; then STAGE="stage 1 (--no-kill: iCuda's own client through icudad, which alone clears)"
elif [ "$KICUDAD" = 1 ]; then STAGE="stage 3 (--kill-icudad: icudad under icuda-supervise, icudad SIGKILLed mid-decode, the supervisor's one-shot clear)"
else STAGE="stage 2 (the kill: iCuda's own client SIGKILLed mid-decode; icudad alone clears)"; fi

STAMP=$(date +%Y%m%d-%H%M%S)
if [ "$DETACHED" = 1 ] && [ -n "${KC_RUN_DIR:-}" ]; then D=$KC_RUN_DIR
else D=$LOGROOT/card-fault-$STAMP$(if [ "$RUNBENCH" = 1 ]; then [ "$MCCLIENT" = 1 ] && echo -bench-macuda || echo -bench
  elif [ "$RUNMODEL" = 1 ]; then echo -model; elif [ "$RECBOOT" = 1 ]; then echo -record; elif [ "$NOKILL" = 1 ]; then echo -nokill; elif [ "$KICUDAD" = 1 ]; then echo -killicudad; fi); fi
# --record-boot: the private run directory contains the trace.
REC_PREFIX=$D/boot
LDIR=/tmp/icuda-card.XXXXXX
LISTEN=$LDIR/icudad.sock
NOHELPER=$D/no-bmclear-helper   # never created: macuda's helper path points at nothing
NOAPP=/nonexistent/icuda-card-test/TinyGPU   # TINYGPU_APP for the client: no tinynv-bmclear it starts can start a server

# every command the run uses, built once, so the plan printed by --dry-run is what runs
KPRED='eventMessage CONTAINS "DART" OR eventMessage CONTAINS "apciec" OR eventMessage CONTAINS "Read Response"'
KSTART=
SETSID=(perl -MPOSIX -e 'POSIX::setsid() >= 0 or die "setsid: $!\n"; exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
NOSIG=(perl -e '$SIG{INT} = $SIG{TERM} = $SIG{HUP} = "IGNORE"; exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
DETACH=(perl -MPOSIX -e '$SIG{HUP} = "IGNORE"; my $p = fork; defined $p or die "fork: $!\n"; exit 0 if $p;
  POSIX::setsid() >= 0 or die "setsid: $!\n"; $p = fork; defined $p or die "fork: $!\n"; exit 0 if $p;
  exec { $ARGV[0] } @ARGV or die "exec $ARGV[0]: $!\n"')
build_cmds() {
  PREFLIGHT_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK -u ICUDA_BMCLEAR_REAL_OK sh "$PREFLIGHT")
  ICUDAD_CMD=(env -u ICUDAD_REAL_READONLY_OK -u ICUDA_BMCLEAR_REAL_OK "${SETSID[@]}" "$B/icudad" --card --listen "$LISTEN" --upstream "$SOCK")
  # stage 3: the supervisor with the plist's icudad arguments; it adds --upstream itself. It gets the clear's opt-in
  # (ICUDA_BMCLEAR_REAL_OK, which its clear checks again) and icudad's (ICUDAD_REAL_CARD_OK), not the read-only one.
  SUP_CMD=(env -u ICUDAD_REAL_READONLY_OK "${SETSID[@]}" "$B/icuda-supervise" --bmclear "$B/icuda-bmclear" --sock "$SOCK" --grace-s 100
           --clear-deadline-ms 20000 -- "$B/icudad" --card --confirm-start --listen "$LISTEN")
  PROBE_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK -u ICUDA_BMCLEAR_REAL_OK "$B/robench" "$LISTEN" 1 1)
  CLIENT_KILL=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK -u ICUDA_BMCLEAR_REAL_OK TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP" TINYNV_EMERGENCY_BM=0 TINYNV_WATCHDOG=0
               TINYNV_BMCLEAR_HELPER="$NOHELPER" "${SETSID[@]}" "$CLIENT_BIN" "${ARGS_KILL[@]}")
  CLIENT_NOKILL=(env -u ICUDAD_REAL_CARD_OK -u ICUDAD_REAL_READONLY_OK -u ICUDA_BMCLEAR_REAL_OK -u TINYNV_EMERGENCY_BM -u TINYNV_WATCHDOG -u TINYNV_BMCLEAR_HELPER
                 TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP" "${SETSID[@]}" "$CLIENT_BIN" ${ARGS_NOKILL[@]+"${ARGS_NOKILL[@]}"})
  # --run-model: iCuda's binary, never in null mode, with the firmware named; and the CPU reference: the same binary
  # and arguments with no TINYNV_SOCKET at all (libicuda opens its null device, the shim reports no CUDA device, and
  # llama.cpp runs on the CPU: nothing reaches any socket)
  # The environment is scrubbed: every TINYNV_*, ICUDA_* and ICUDAD_* variable the caller has is unset, and the client
  # gets exactly the allowlist below (a caller's TINYNV_ARCH_CHECK=0 or TINYNV_REASSERT_BME=0 must not reach it).
  # --run-bench also drops macuda's runtime and cuBLAS knobs (TINYCUDART_*, TINYCUBLAS_*, MACUDA_*): a timing must not
  # depend on what the caller exported, and macuda's side (test/card/macuda-bench.sh) scrubs the same set
  SCRUB=() SCRUB_RE='^(TINYNV_|ICUDA_|ICUDAD_)'
  [ "$RUNBENCH" = 1 ] && SCRUB_RE='^(TINYNV_|ICUDA_|ICUDAD_|TINYCUDART_|TINYCUBLAS_|MACUDA_)'
  for v in $(env | grep -Eo "${SCRUB_RE}[A-Za-z0-9_]*=" | tr -d =); do SCRUB+=(-u "$v"); done
  if [ "$RECBOOT" = 1 ]; then
    # the one run that gets ICUDA_RECORD, set here to this run's prefix and allowlisted like the three below
    CLIENT_NOKILL=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_FW_DIR="$FWDIR" ICUDA_RECORD="$REC_PREFIX"
                   TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP" "${SETSID[@]}" "$CLIENT_BIN" ${ARGS_NOKILL[@]+"${ARGS_NOKILL[@]}"})
  elif [ "$ICLIENT" = 1 ]; then
    CLIENT_KILL=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_FW_DIR="$FWDIR" TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP"
                 TINYNV_EMERGENCY_BM=0 TINYNV_WATCHDOG=0 TINYNV_BMCLEAR_HELPER="$NOHELPER"
                 "${SETSID[@]}" "$CLIENT_BIN" "${ARGS_KILL[@]}")
    CLIENT_NOKILL=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_FW_DIR="$FWDIR"
                   TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP" "${SETSID[@]}" "$CLIENT_BIN" "${ARGS_NOKILL[@]}")
  elif [ "$MCCLIENT" = 1 ]; then
    # macuda's binary as in stage 1 (its watchdog and bmclear on, clearing through icudad's socket; TINYGPU_APP so no
    # clear can start a server), with the environment scrubbed the same way as iCuda's
    CLIENT_NOKILL=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_SOCKET="$LISTEN" TINYGPU_APP="$NOAPP" "${SETSID[@]}" "$CLIENT_BIN" "${ARGS_NOKILL[@]}")
  fi
  REF_CMD=(env ${SCRUB[@]+"${SCRUB[@]}"} "$CLIENT_BIN" ${ARGS_NOKILL[@]+"${ARGS_NOKILL[@]}"})
  # --record-boot, after the run and offline: the trace checked, then replayed by test_dev with the same firmware
  # (TINYNV_SOCKET empty: no device is opened; nothing here reaches any socket)
  RCHECK_CMD=(env ${SCRUB[@]+"${SCRUB[@]}"} "$B/bootrec" --check "$REC_PREFIX")
  REPLAY_CMD=(env ${SCRUB[@]+"${SCRUB[@]}"} TINYNV_SOCKET= TINYNV_FW_DIR="$FWDIR" "${KC_FAKE_REPLAY:-$B/drv/test_dev}" "$REC_PREFIX")
  if [ "$NOKILL" = 1 ]; then CLIENT_CMD=("${CLIENT_NOKILL[@]}"); else CLIENT_CMD=("${CLIENT_KILL[@]}"); fi
  READ_CMD=(env -u ICUDAD_REAL_CARD_OK -u ICUDA_BMCLEAR_REAL_OK "${NOSIG[@]}" "$B/robench" "$SOCK" 1 1)
  KERNLOG_CMD=(/usr/bin/log stream --style syslog --predicate "$KPRED")
  KSHOW_CMD=(/usr/bin/log show --style syslog --start "${KSTART:-<run start>}" --predicate "$KPRED")
  KSHOW3_CMD=(/usr/bin/log show --style syslog --start "${KMARK:-<kill second>}" --predicate "$KPRED")
  if [ -n "${KC_KERNLOG_CMD:-}" ]; then
    KERNLOG_CMD=("$KC_KERNLOG_CMD" stream)
    KSHOW_CMD=("$KC_KERNLOG_CMD" show "${KSTART:-}")
    KSHOW3_CMD=("$KC_KERNLOG_CMD" show-after "${KMARK:-}")
  fi
}
build_cmds
# Counted on the KERNEL's lines only: `log` logs its own invocation, predicate and all, which matches both the
# predicate and FAULT_RE ("Read Response"). On macuda's step B logs: 404 and 22 fault lines in the two streams.
FAULT_RE='DART exception|_dartErrorHandler|InvalidPTE|PTE invalid|Read Response'
faults() { grep -E 'kernel\[0\]' "$1" 2>/dev/null | grep -E -- "$FAULT_RE"; }
q() { local s= a; for a in "$@"; do s="$s $(printf '%q' "$a")"; done; printf '%s' "${s# }"; }
# the watch command for a run directory: waits (at most $2 s, default 120) for run.pid, then for DONE or the pid's end
watch_cmd() { printf 'D=%s; i=0; while [ ! -s "$D/run.pid" ] && [ ! -f "$D/DONE" ] && [ $i -lt %s ]; do sleep 1; i=$((i + 1)); done; if [ ! -s "$D/run.pid" ] && [ ! -f "$D/DONE" ]; then echo "NO RUN PID: the detached run wrote no run.pid in %s s; it may never have started, or may still be starting: pgrep -fl kill-client.sh; do not launch again before you know"; else while [ ! -f "$D/DONE" ] && kill -0 "$(cat "$D/run.pid" 2>/dev/null)" 2>/dev/null; do sleep 5; done; sleep 1; if [ -f "$D/DONE" ]; then cat "$D/DONE"; else echo "THE RUN DIED WITHOUT DONE: read run.log; the runbook section for this line applies"; fi; fi; tail -n 80 "$D/run.log" 2>/dev/null' "$(printf '%q' "$1")" "${2:-120}" "${2:-120}"; }

# ---------------------------------------------------------------- --dry-run: the plan, nothing run
if [ "$DRY" = 1 ]; then
  MODEL_NOTE=
  DRY_STATUS=0
  if [ "$RECBOOT" = 0 ] && [ ! -f "$MODEL" ]; then
    if [ "$MODEL_EXPLICIT" = 1 ]; then
      MODEL_NOTE="  REFUSED: explicit KC_MODEL is missing: $MODEL (omit it to use the pinned default)"
      DRY_STATUS=1
    elif [ -n "${KC_TEST_MODEL:-}" ]; then
      MODEL_NOTE="  REFUSED: explicit KC_TEST_MODEL is missing: $MODEL"
      DRY_STATUS=1
    else
      MODEL_NOTE="  missing: the real run downloads it with: bash $HERE/toolchain/fetch-model.sh"
    fi
  fi
  cat <<EOF
kill-client --dry-run: the real run's plan; nothing below is run now.
  server socket   $SOCK$([ "$IS_REAL" = 1 ] && echo '   (the real one)')
  icudad socket   $LISTEN   (a fresh private directory, mktemp -d)
  run directory   $LOGROOT/card-fault-<YYYYmmdd-HHMMSS>[-nokill|-model|-bench|-bench-macuda]/   (run.log, run.pid, DONE, icudad.log, client.out, client.err, ...)
  macuda          $MACUDA      build  $B
  client          $CLIENT_BIN$([ "$CLIENT_MISSING" = 1 ] && echo '   MISSING')
$([ "$CLIENT_MISSING" = 1 ] && { echo "  build command:    cd $(printf '%q' "$HERE") && $MISSING_HINT"; [ "$RECBOOT" = 1 ] || echo "  pipeline command: $PIPELINE_CMD"; })
  bmclear helper  $HELPER   (for the operator steps only; the run never starts it)
  firmware        $FWDIR (verify: bash $HERE/toolchain/fetch-firmware.sh --dest $(printf '%q' "$FWDIR") --verify)
$MODEL_NOTE
  binaries built  $(ls -d "$MACUDA"/cuda-shim/build/bin* 2>/dev/null | tr '\n' ' ')
$([ -n "$TEST_KNOBS" ] && echo "  TEST OVERRIDES:$TEST_KNOBS")

THE TWO STAGES, in order (stage 2 only after stage 1 PASSed), each launched DETACHED (the command returns at once):
  stage 1:  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present --no-kill
  stage 2:  ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present
  then the first model on iCuda (after both stages PASSed): ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present --run-model
  the boot recording (docs/boot-trace.zh-TW.md; after both stages PASSed): ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present --record-boot
  the bench (docs/bench.zh-TW.md; after test/card/macuda-bench.sh, macuda's binary straight on the socket):
            ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present --run-bench
  and, optionally, macuda's binary through icudad (the proxy's cost; NOT iCuda's build):
            ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 $SELF --owner-present --run-bench --macuda-client
  stage 3 (phase 1; only after stage 2 PASSed, by the owner's decision: it triggers the dext bug on purpose):
            ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 ICUDA_BMCLEAR_REAL_OK=1 $SELF --owner-present --kill-icudad
  the launch: checks, mkdir <run dir>, then
  + KC_DETACHED=1 KC_RUN_DIR=<run dir> $(q "${DETACH[@]}") bash $SELF <args> --foreground < /dev/null >> <run dir>/run.log 2>&1
    (double fork, setsid, SIGHUP ignored); prints the run directory, <run dir>/run.pid and the watch command:
  + $(watch_cmd "<run dir>")
    DONE appears at every end of the run (PASS, FAIL, INCONCLUSIVE, or STOPPED with the operator steps in run.log)

1 preflight (stop on any failure)
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-before.txt     # last line must say "VERDICT: OK"
  + pgrep -f $(q "$SERVER_PAT")     # exactly one pid: the TinyGPU server, recorded
  + lsof -F pf -- $(q "$SOCK")     # held by that pid alone, on exactly one descriptor (no client being served)
  + pgrep -fl $(q "$GPU_PAT")     # must find nothing
$([ "$RUNMODEL" = 1 ] && echo "  + $(q "${REF_CMD[@]}") > \$D/cpu-ref.out 2> \$D/cpu-ref.err     # --run-model: the CPU reference, no socket")
2 icudad, and its upstream's first reply
$([ "$KERNLOG" = 1 ] && echo "  + $(q "${KERNLOG_CMD[@]}") > \$D/kern-stream.log &     # the kernel's DART lines, all run long")
  + $(q "${ICUDAD_CMD[@]}") 2> \$D/icudad.log < /dev/null &
      wait for "icudad: listening on" and "card: upstream ... allowed by --card and ICUDAD_REAL_CARD_OK=1"
  + $(q "${PROBE_CMD[@]}") > \$D/probe.txt     # client 1; exit 0, or 3 (bus master on at the baseline)
      wait for icudad's "teardown of client 1 done" and its "clear: ... bus master off"; WEDGED: stop
3 the client (client 2)
  stage 1$([ "$ICLIENT" = 1 ] && echo " (iCuda's binary has no in-process safety net: icudad alone clears; firmware $FWDIR, environment scrubbed)" || echo " (MACUDA'S binary, safety nets on; environment scrubbed)"):
  + $(q "${CLIENT_NOKILL[@]}") > \$D/client.out 2> \$D/client.err < /dev/null &
$(if [ "$RUNBENCH" = 1 ]; then echo "      --run-bench: no pairing check (lsof) while it runs: nothing but the bench in the timed window"
  else echo "      once client.out >= $TRIGGER_BYTES bytes: the step-4 pairing checked and logged (not gated on)"; fi)
      wait for its exit (at most $CLIENT_TIMEOUT s), 0 expected; then no tinynv-bmclear left before step 6
  stage 2 (iCuda's own client; icudad alone clears):
  + $(q "${CLIENT_KILL[@]}") > \$D/client.out 2> \$D/client.err < /dev/null &
      wait for icudad's "client 2 connected", then client.out >= $TRIGGER_BYTES bytes (at most $TRIGGER_TIMEOUT s)
4 stage 2: the kill, after a delay drawn from [$KILL_MIN, $KILL_MAX] ms, only if: the client is alive and is $CLIENT_BIN;
  pgrep -f $(q "$BMCLEAR_PAT") finds nothing; icudad still serves it; and
  + lsof -a -U -p <client pid> -F dn; lsof -a -U -p <icudad pid> -F dn; lsof -a -U -p <server pid> -F dn
      (a) the client's only unix socket is paired with an icudad descriptor on $LISTEN
      (b) no client socket is on, or paired with, $SOCK (each points at icudad or at the client itself)
      (c) the server holds $SOCK twice: its listen socket and one connection, paired with icudad's one upstream
  + kill -KILL <client pid>
5 icudad's teardown of client 2 (at most $TEARDOWN_TIMEOUT s): "client 2 gone", "drain: ...", "clear: PCI_COMMAND read ..,
  wrote .., read back ..: bus master off", "teardown of client 2 done in .. ms"; timings printed. WEDGED or no line: stop,
  icudad left running, operator steps printed. icudad gone: the operator steps give the one-shot clear:
  + $ONESHOT
6 stop icudad, then the independent checks
  + kill -TERM <icudad pid>     # wait at most $STOP_TIMEOUT s for exit 0 and "bus master off and read back"
  + $(q "${READ_CMD[@]}") > \$D/after-read.txt     # INT/TERM/HUP ignored; exit 3 = bus master ON: run the one-shot clear
  + $(q "${PREFLIGHT_CMD[@]}") > \$D/preflight-after.txt     # "VERDICT: OK", DART line
$([ "$KERNLOG" = 1 ] && echo "  + kill <log stream pid>; $(q "${KSHOW_CMD[@]}") > \$D/kern-show.log
      kernel[0] lines matching $(q "$FAULT_RE") in either file: must be none")
  + pgrep -f $(q "$SERVER_PAT")     # the same pid as in step 1
$([ "$RECBOOT" = 1 ] && echo "6b --record-boot, offline (the card is no longer used): the trace at $REC_PREFIX.trace / .blob
  + $(q "${RCHECK_CMD[@]}")     # complete (renamed at the client's exit), parses, every read matches its blob
  + $(q "${REPLAY_CMD[@]}") > \$D/replay.out     # the replay, gated: exit 0, 'all checks passed', 0 divergences")
7 VERDICT: PASS / FAIL / INCONCLUSIVE (exit 0 / 1 / 2; INCONCLUSIVE: rerun).
  stage 1 PASS also needs: client exit 0 and a bus-master-on write by it through icudad.
  stage 2 PASS also needs: kill sent, client exit 137, bus master ON at the kill.
  every iCuda client mode (default stage 2, --no-kill, --kill-icudad, --run-model, --run-bench, --record-boot): firmware
  is verified; the binary carries this tree's build ($EXPECT_BUILD, committed on the real socket), its CUDA image is
  sm_86 only (bootrec has no CUDA image), and the probe's vendor_device is an RTX 3060 before the client starts.
  --run-model: refused before anything starts unless the binary carries this tree's build ($EXPECT_BUILD, committed on
  the real socket) and only sm_86 code; after the probe, unless its vendor_device is an RTX 3060 (icudad stopped).
  PASS also needs (else FAIL): the client's '[icudart] libicuda build' line is that build; 'Device 0: <chip> (sm_86),
  compute capability 8.6' for the chip the probe read; all layers offloaded; no 'failed to initialize CUDA' and no
  '[icudart] no GPU'; 'decoded N tokens' with N the tokens asked for, and llama.cpp's prompt eval line and N-1 eval
  runs. The client's environment: every TINYNV_*, ICUDA_*, ICUDAD_* unset, then TINYNV_FW_DIR, TINYNV_SOCKET and
  TINYGPU_APP set. Whether the text is coherent is the owner's call: run.log shows it beside the CPU reference.
  --run-bench: the same refusals (build $EXPECT_BUILD and sm_86 code only, for iCuda's binary; the 3060 after the probe);
  no CPU reference. PASS also needs: client exit 0, a bus-master-on write by it through icudad, the build line (iCuda's:
  that build; --macuda-client: a '[tinycudart] libtinynv build' id the binary carries), the GA106 (sm_86) device line,
  no CPU fallback ('failed to initialize CUDA', '[icudart] no GPU', 'found 0 CUDA devices'), and llama-bench's table
  in client.out with exactly one pp$BENCH_P row and one tg$BENCH_N row, each 't/s' a 'mean ± sd'. Both are printed.
  The table's backend column says CUDA even on a CPU fallback (it lists registries, not devices): not used.
  --record-boot: the build check of $B/bootrec ($EXPECT_BUILD), no CPU reference, no model. The client's environment:
  every TINYNV_*, ICUDA_*, ICUDAD_* unset, then TINYNV_FW_DIR, ICUDA_RECORD=$REC_PREFIX, TINYNV_SOCKET and TINYGPU_APP
  set. PASS also needs: client exit 0 with 'bootrec: booted', the build line, a bus-master-on write through icudad, the
  trace complete and checked (bootrec --check), and its replay (test_dev) exit 0 with 'all checks passed' and
  '0 divergences' (else FAIL; the trace is kept and replayed again offline once fixed). A boot that needed a second
  attempt ('boot attempt N did not finish') is INCONCLUSIVE: the replay runs one attempt, so record again.
  The client's environment: every TINYNV_*, ICUDA_*, ICUDAD_*, TINYCUDART_*, TINYCUBLAS_*, MACUDA_* unset.
STAGE 3 (--kill-icudad) differs:
  2 + $(q "${SUP_CMD[@]}") 2> \$D/icudad.log < /dev/null &
      its clear first must exit 0; then "icudad started, pid N" (icudad --card --confirm-start, upstream added by the supervisor)
  4 the stage 2 gates, plus the supervisor alive and icudad its child; then kill -KILL <icudad pid> (not the client)
  5 the supervisor's clear: it must exit 1 with "one-shot clear exited 0 ... bus master read back OFF"; the clear's
    first read is the bus master state after the kill; the client exits by itself or is SIGKILLed after 15 s
$([ "$KERNLOG" = 1 ] && echo "    kernel stream faults are split by their timestamps at the kill's second; then
  + $(q "${KSHOW3_CMD[@]}") > \$D/kern-show-after.log")
  6 no SIGTERM; the direct read, preflight, the kernel's lines as above
  7 PASS: verified clear within a 5000 ms kill-to-supervisor-exit upper bound, no DART fault lines before or after the mark,
    read, preflight, server pid; INCONCLUSIVE: the kill did not reach icudad, or bus master was off at the clear
EOF
  exit "$DRY_STATUS"
fi

# ---------------------------------------------------------------- checks before anything starts
[ "$OWNER" = 1 ] || die0 "refusing: the card fault test runs only with the owner present (--owner-present); see docs/card-fault-test.zh-TW.md"
[ "${ICUDAD_REAL_CARD_OK:-}" = 1 ] || die0 "refusing: ICUDAD_REAL_CARD_OK=1 is the human's opt-in for icudad --card on the real server; not set"
[ "${ICUDAD_REAL_READONLY_OK:-}" = 1 ] || die0 "refusing: ICUDAD_REAL_READONLY_OK=1 (for the read-only direct read with robench) is not set"
for x in icudad robench; do [ -x "$B/$x" ] || die0 "$B/$x is missing (make first)"; done
if [ "$KICUDAD" = 1 ]; then
  [ "${ICUDA_BMCLEAR_REAL_OK:-}" = 1 ] || die0 "refusing: stage 3 needs ICUDA_BMCLEAR_REAL_OK=1, the human's opt-in for the supervisor's one-shot clear on the real server; not set"
  for x in icuda-supervise icuda-bmclear; do [ -x "$B/$x" ] || die0 "$B/$x is missing (make first)"; done
fi
[ -x "$CLIENT_BIN" ] || die0 "no client binary at $CLIENT_BIN"
[ -f "$PREFLIGHT" ] || die0 "no preflight at $PREFLIGHT"
if [ "$ICLIENT" = 1 ]; then
  if [ -n "${KC_TEST_FW_DIR:-}" ]; then
    [ -d "$FWDIR/nvidia" ] || die0 "no GSP firmware at $FWDIR (fetch with toolchain/fetch-firmware.sh)"
  else
    bash "$HERE/toolchain/fetch-firmware.sh" --dest "$FWDIR" --verify || die0 "GSP firmware verification failed at $FWDIR; see toolchain/fetch-firmware.sh"
  fi
fi
if [ "$RECBOOT" = 1 ]; then
  for x in bootrec drv/test_dev; do [ -x "$B/$x" ] || die0 "$B/$x is missing (make first)"; done
  [ ! -e "$REC_PREFIX.trace" ] && [ ! -e "$REC_PREFIX.trace.part" ] || die0 "a trace exists already at $REC_PREFIX"
fi
if [ "$ICLIENT" = 1 ]; then
  if [ "$IS_REAL" = 1 ]; then case $EXPECT_BUILD in *-dirty|*nogit) die0 "refusing: this tree ($EXPECT_BUILD) has uncommitted changes; the run must name a commit" ;; esac; fi
  # the binary itself (the stand-in of the mock rehearsal is a script and is checked by its output only): the build it
  # carries is this tree's, and every CUDA image in it is sm_86
  if [ -z "${KC_FAKE_CLIENT:-}" ]; then
    emb=$(strings -a "$CLIENT_BIN" | grep -m1 '^icuda ')
    [ "$emb" = "$EXPECT_BUILD" ] || die0 "refusing: $CLIENT_BIN carries build '${emb:-none}', not this tree's '$EXPECT_BUILD' (relink: docs/$([ "$RUNBENCH" = 1 ] && echo bench || echo first-model).zh-TW.md)"
    if [ "$RECBOOT" = 0 ]; then
      sm=$(python3 "$HERE/test/card/bin-sm.py" "$CLIENT_BIN" 2>&1)
      case "$sm" in "sm=86 images="[1-9]*" other_entries=0") ;; *) die0 "refusing: $CLIENT_BIN is not sm_86 code only ($sm)" ;; esac
    fi
  fi
fi
command -v lsof >/dev/null || die0 "lsof not found"
if [ "$RECBOOT" = 0 ]; then
  if [ "$MODEL_EXPLICIT" = 0 ] && [ -z "${KC_TEST_MODEL:-}" ]; then
    if [ "$DETACHED" = 1 ]; then FETCH_MODEL_CMD+=(--verify); fi
    "${FETCH_MODEL_CMD[@]}" || die0 "pinned model fetch/verification failed; rerun: bash $HERE/toolchain/fetch-model.sh"
  fi
  [ -f "$MODEL" ] || die0 "no model at $MODEL"
fi

# ---------------------------------------------------------------- the detached launch
if [ "$FG" = 0 ]; then
  [ ! -e "$D" ] || die0 "$D exists already"
  mkdir -p "$D" || die0 "cannot create $D"
  {
    echo "$(date +%H:%M:%S) kill-client: launched detached by pid $$ (parent $PPID): $STAGE"
    echo "$(date +%H:%M:%S) kill-client: macuda $(canon_dir "$MACUDA"), build $(canon_dir "$B"), server socket $SOCK"
  } >> "$D/run.log"
  KC_DETACHED=1 KC_RUN_DIR="$D" "${DETACH[@]}" bash "$SELF" ${ARGS[@]+"${ARGS[@]}"} --foreground < /dev/null >> "$D/run.log" 2>&1 ||
    die0 "the detached start failed (see $D/run.log)"
  i=0; while [ ! -s "$D/run.pid" ] && [ $i -lt 600 ]; do sleep 0.05; i=$((i + 1)); done
  if [ ! -s "$D/run.pid" ]; then
    # The detached child may still be starting on a slow disk. Leave its log alone.
    cat >&2 <<EOF
kill-client: the detached run has not written $D/run.pid in 30 s. It MAY STILL BE STARTING: do not launch again.
  check:  tail -n 20 $D/run.log; pgrep -fl 'kill-client.sh .*--foreground'
  watch:  $(watch_cmd "$D")
EOF
    exit 3
  fi
  cat <<EOF
kill-client: $STAGE
kill-client: running DETACHED, pid $(cat "$D/run.pid") (its own session; this shell, its process group or the tool that
             started it can go away without touching it)
  run directory  $D
  pid file       $D/run.pid
  log            $D/run.log
  done marker    $D/DONE   (written at every end: exit status and verdict line; STOPPED runs leave the operator steps in run.log)
  watch:         $(watch_cmd "$D")
EOF
  exit 0
fi

# ---------------------------------------------------------------- the run (--foreground, or the detached child)
if [ "$DETACHED" = 1 ]; then
  [ -d "$D" ] || die0 "the run directory $D is not there"
else
  [ ! -e "$D" ] || die0 "$D exists already"
  mkdir -p "$D" || die0 "cannot create $D"
fi
now_ms() { perl -MTime::HiRes=time -e 'printf "%d\n", time * 1000'; }
mono_ms() { perl -MTime::HiRes=clock_gettime,CLOCK_MONOTONIC -e 'printf "%d\n", int(clock_gettime(CLOCK_MONOTONIC) * 1000) + ($ARGV[0] || 0)' "${1:-0}"; }
T0=$(now_ms)
# detached, stdout IS run.log; in the foreground, to the terminal and run.log both
say() {
  local l; l="$(date +%H:%M:%S) kill-client: $*"
  printf '%s\n' "$l"
  [ "$DETACHED" = 1 ] || printf '%s\n' "$l" >> "$D/run.log"
}
block() { if [ "$DETACHED" = 1 ]; then cat; else tee -a "$D/run.log"; fi; }
IPID= CPID= KPID= PID0= RECORDED= LEAVE_KERNLOG= KILLED=0 KRC= EARLY=0 SPID=

server_pids() { pgrep -f "$SERVER_PAT" | sort -n | tr '\n' ' ' | sed 's/ $//'; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
icudad_gone() { [ -n "$IPID" ] && ! alive "$IPID"; }
after_record() {
  RECORDED=1
  local now; now=$(server_pids)
  say "TinyGPU server pid after: ${now:-none} (before: $PID0)"
  [ "$now" = "$PID0" ]
}
operator_steps() {
  {
    echo "==== OPERATOR STEPS ($*) ===="
    echo "state: icudad pid ${IPID:-none} ($(alive "$IPID" && echo running || echo 'NOT running')), client pid ${CPID:-none} ($(alive "$CPID" && echo running || echo 'not running')), logs $D"
    alive "$KPID" && echo "the kernel log reader (pid $KPID) is left running into $D/kern-stream.log; kill $KPID when done"
    if [ -n "$SPID" ]; then
      if alive "$SPID"; then
        echo "stage 3: icudad runs under icuda-supervise (pid $SPID), which clears by itself the moment icudad is gone. Do not kill"
        echo "the supervisor alone (nobody would clear then). To stop both: kill -TERM $SPID (passed on to icudad; icudad clears and"
        echo "exits 0; if it is WEDGED the supervisor SIGKILLs it after 100 s and runs the clear). Its log is $D/icudad.log."
      else
        echo "stage 3: the supervisor (pid $SPID) is gone; its last lines in $D/icudad.log say whether its clear read bus master back off."
      fi
    fi
    if icudad_gone; then
      cat <<EOF
icudad (pid $IPID) is GONE. It no longer holds the server session, so nothing stands between a card that may still be
bus mastering and the dext's teardown of that session. Run the one-shot bus-master clear on the server's socket NOW:
   $ONESHOT
(it reads PCI_COMMAND, unconditionally writes it without bit 2, reads it back; exit 0 = bus mastering off).
Then iCuda's preflight (sh $HERE/tools/preflight.sh), and icudad's log for why it went: $D/icudad.log
EOF
      alive "$CPID" && echo "the client (pid $CPID) still runs; it has lost its connection with icudad and should exit by itself."
    else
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
      (docs/card-fault-test.zh-TW.md): iCuda preflight; tools/dart-stale.sh --clear only where preflight asks for it; or
   b. kill -KILL ${IPID:-<icudad pid>} and at once run the one-shot clear on the server's socket, accepting the window between the two:
      $ONESHOT
EOF
    fi
  } | block
}
stop_kernlog() { if [ -z "$LEAVE_KERNLOG" ] && alive "$KPID"; then kill "$KPID" 2>/dev/null; wait "$KPID" 2>/dev/null; fi; KPID=${LEAVE_KERNLOG:+$KPID}; }
# stop here, leaving icudad and the client exactly as they are
halt() {
  say "STOPPED: $*"
  LEAVE_KERNLOG=1
  operator_steps "$*"
  VERDICT_LINE="VERDICT: FAIL (STOPPED: $*)"
  say "$VERDICT_LINE"
  sync
  exit 1
}
on_exit() {
  local rc=$?
  stop_kernlog
  if [ -n "$PID0" ] && [ -z "$RECORDED" ]; then after_record || rc=1; fi
  printf 'exit=%s\n%s\n' "$rc" "${VERDICT_LINE:-no verdict (see run.log)}" > "$D/DONE"
  sync
  exit $rc
}
on_signal() {
  trap - INT TERM HUP
  say "interrupted ($1): nothing was signalled; icudad and the client run in their own sessions"
  LEAVE_KERNLOG=1
  operator_steps "this script was interrupted"
  VERDICT_LINE="VERDICT: FAIL (STOPPED: interrupted by $1)"
  exit 130
}
trap on_exit EXIT
trap 'on_signal SIGINT' INT
trap 'on_signal SIGTERM' TERM
trap 'on_signal SIGHUP' HUP
echo $$ > "$D/run.pid"
LDIR=$(mktemp -d /tmp/icuda-card.XXXXXX) || die0 "mktemp"
LISTEN=$LDIR/icudad.sock
build_cmds
[ "$LISTEN" != "$SOCK" ] || die0 "the icudad socket may not be the server's"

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
# a process's unix sockets, one per line: "<address> <name>" (name: a path, or ->0x<peer address>)
usock() { lsof -a -U -p "$1" -F dn 2>/dev/null | awk '/^d/ { d = substr($0, 2) } /^n/ { print d, substr($0, 2) }'; }
# A SHARED SINK: a socket whose peer is the peer of other sockets too (two or more distinct local addresses, across every
# unix socket lsof shows this user). A connected stream socket's peer is the one socket at its other end, whose peer is
# it; only a datagram receiver, such as the system log's /var/run/syslog, is the peer of many. The server's socket is a
# stream socket (a datagram connect() to it fails), so a socket into a shared sink is no channel to the server, and it is
# left out of the three checks below - logged, not hidden. (The ASAN runtime holds one in every process; so may any
# program that calls syslog().)
sinks() {
  lsof -U -F dn 2>/dev/null | awk '/^d/ { d = substr($0, 2) } /^n->/ { print d, substr($0, 4) }' | sort -u |
    awk '{ n[$2]++ } END { for (p in n) if (n[p] > 1) print p }'
}
# drop "<address> -><peer>" lines whose peer is a shared sink (the list goes through the environment: BSD awk refuses a
# newline in a -v value, which would empty the output and fail the checks)
nosink() { SINKS="$SINKS" awk 'BEGIN { split(ENVIRON["SINKS"], a, "\n"); for (k in a) if (a[k] != "") sk[a[k]] = 1 } !($2 ~ /^->/ && (substr($2, 3) in sk))'; }
# the three pairing checks before the kill; PAIR_WHY empty when all hold
pair_check() {
  local c i s cn cpeer icl iup srv sn own bad
  SINKS=$(sinks)
  c=$(usock "$CPID"); i=$(usock "$IPID"); s=$(usock "$PID0")
  printf '%s\n' "client $CPID:" "$c" "icudad $IPID:" "$i" "server $PID0:" "$s" | sed 's/^/  lsof: /' | block
  printf '%s\n' "$c" "$i" | awk '$2 ~ /^->/' | SINKS="$SINKS" awk 'BEGIN { split(ENVIRON["SINKS"], a, "\n"); for (k in a) if (a[k] != "") sk[a[k]] = 1 } substr($2, 3) in sk { print "  lsof: " $1 " " $2 ": a shared sink (a datagram receiver such as the system log), not a connection; left out" }' | block
  c=$(printf '%s\n' "$c" | nosink); i=$(printf '%s\n' "$i" | nosink)
  PAIR_WHY=
  icl=$(printf '%s\n' "$i" | awk -v L="$LISTEN" '$2 == L { print $1 }')
  cn=$(printf '%s\n' "$c" | grep -c .)
  cpeer=$(printf '%s\n' "$c" | awk '$2 ~ /^->/ { print substr($2, 3) }')
  # (a)
  if [ "$cn" != 1 ] || [ -z "$cpeer" ] || ! printf '%s\n' "$icl" | grep -qxF -- "$cpeer"; then
    PAIR_WHY="(a) the client has $cn unix socket(s), not exactly one paired with icudad's listen socket $LISTEN"
  fi
  # (b)
  srv=$(printf '%s\n' "$s" | awk -v S="$SOCK" '$2 == S { print $1 }')
  own=$(printf '%s\n' "$c" | awk '{ print $1 }')
  bad=$(printf '%s\n' "$c" | awk -v S="$SOCK" '$2 == S { print "named " $2 }')
  for p in $(printf '%s\n' "$c" | awk '$2 ~ /^->/ { print substr($2, 3) }'); do
    if printf '%s\n' "$srv" | grep -qxF -- "$p"; then bad="$bad paired-with-server:$p"
    elif ! printf '%s\n%s\n' "$icl" "$own" | grep -qxF -- "$p"; then bad="$bad points-elsewhere:$p"; fi
  done
  [ -z "$bad" ] || PAIR_WHY="${PAIR_WHY:+$PAIR_WHY; }(b) a client socket is on or toward the server, or neither icudad's nor its own:$bad"
  # (c)
  sn=$(printf '%s\n' "$srv" | grep -c .)
  iup=$(printf '%s\n' "$i" | awk '$2 ~ /^->/ { print substr($2, 3) }')
  if [ "$sn" != 2 ] || [ "$(printf '%s\n' "$iup" | grep -c .)" != 1 ] || ! printf '%s\n' "$srv" | grep -qxF -- "$iup"; then
    PAIR_WHY="${PAIR_WHY:+$PAIR_WHY; }(c) the server holds $SOCK on $sn descriptor(s), not its listen socket plus one connection paired with icudad's one upstream"
  fi
}

say "$STAGE"
say "card fault test: server socket $SOCK, icudad socket $LISTEN, logs $D"
say "macuda $(canon_dir "$MACUDA"), build $(canon_dir "$B")"
[ -n "$TEST_KNOBS" ] && say "TEST OVERRIDES (mock rehearsal):$TEST_KNOBS"
env | grep -E '^(TINYNV_|ICUDAD_)' | sed 's/^/  inherited env: /' | block
say "load: $(uptime)"

# ---- 1 preflight
say "1 preflight: $(q "${PREFLIGHT_CMD[@]}")"
"${PREFLIGHT_CMD[@]}" > "$D/preflight-before.txt" 2>&1
tail -1 "$D/preflight-before.txt" | grep -q "VERDICT: OK" || { tail -3 "$D/preflight-before.txt" | block; die0 "preflight did not say VERDICT: OK (see $D/preflight-before.txt); nothing started"; }
grep -E 'DART|dext instances|no dext record|no usable dext instance' "$D/preflight-before.txt" | sed 's/^ */  preflight: /' | block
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
if [ "$RUNMODEL" = 1 ]; then
  say "1b the CPU reference (no socket, nothing reaches the card): $(q "${REF_CMD[@]}")"
  "${REF_CMD[@]}" > "$D/cpu-ref.out" 2> "$D/cpu-ref.err" < /dev/null
  say "CPU reference: exit $?, $(grep -Eo 'decoded [0-9]+ tokens' "$D/cpu-ref.err" | head -1); text: $(tr '\n' ' ' < "$D/cpu-ref.out" | cut -c1-200)"
  GPU=$(pgrep -fl "$GPU_PAT" 2>/dev/null)
  [ -z "$GPU" ] || { printf '%s\n' "$GPU" | sed 's/^/  running: /' | block; die0 "a GPU process is running after the CPU reference"; }
fi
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
if [ "$KICUDAD" = 1 ]; then
  say "2 the supervisor and icudad: $(q "${SUP_CMD[@]}")"
  "${SUP_CMD[@]}" 2> "$D/icudad.log" < /dev/null > /dev/null &
  SPID=$!
  say "supervisor pid $SPID"
  wait_log "$D/icudad.log" "icuda-supervise\[[0-9]+\]: icudad started, pid [0-9]+" 60 "$SPID"
  case $? in
  0) ;;
  2) cat "$D/icudad.log" | block; SPID=; die0 "the supervisor exited before it started icudad" ;;
  *) halt "the supervisor did not start icudad within 60 s (its clear first is bounded at about 35 s)" ;;
  esac
  grep -E "one-shot clear|icuda-bmclear\[" "$D/icudad.log" | sed 's/^/  /' | cut -c1-220 | block
  grep -q "one-shot clear exited 0 after .* ms: bus master read back OFF" "$D/icudad.log" || halt "the supervisor's clear first did not read bus master back off"
  IPID=$(sed -n 's/.*icuda-supervise\[[0-9]*\]: icudad started, pid \([0-9]*\).*/\1/p' "$D/icudad.log" | head -1)
  say "icudad pid $IPID (the supervisor's child: $([ "$(ps -o ppid= -p "$IPID" 2>/dev/null | tr -d ' ')" = "$SPID" ] && echo yes || echo NO))"
  wait_log "$D/icudad.log" "upstream session 1 confirmed in|icudad: WEDGED" 30 "$IPID"
  case $? in 0) ;; 2) halt "icudad (pid $IPID) exited before confirming its session" ;; *) halt "icudad did not confirm its session in 30 s" ;; esac
  grep -q "icudad: WEDGED" "$D/icudad.log" && halt "icudad is WEDGED at start (its --confirm-start)"
else
say "2 icudad: $(q "${ICUDAD_CMD[@]}")"
"${ICUDAD_CMD[@]}" 2> "$D/icudad.log" < /dev/null > /dev/null &
IPID=$!
say "icudad pid $IPID"
fi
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
VD=$(sed -n 's/^vendor_device=//p' "$D/probe.txt")
CHIP=$(chip_of "$VD")
[ "$CARDCHK" = 1 ] && say "probe: vendor_device ${VD:-unread}: ${CHIP:-not an RTX 3060}"
wait_log "$D/icudad.log" "teardown of client 1 done|icudad: WEDGED" 90 "$IPID"
case $? in 0) ;; 2) halt "icudad died during the probe's teardown" ;; *) halt "icudad did not finish the probe's teardown in 90 s" ;; esac
grep -q "icudad: WEDGED" "$D/icudad.log" && { grep "WEDGED" "$D/icudad.log" | block; halt "icudad is WEDGED after the probe (before any client work)"; }
seg 1 | grep -E "icudad: clear: .*bus master off" | sed 's/^/  /' | block
seg 1 | grep -q "icudad: clear: .*bus master off" || halt "no verified clear in icudad's teardown of the probe"
if [ "$CARDCHK" = 1 ] && [ -z "$CHIP" ]; then
  # not the card the binaries are built for: nothing more is sent; icudad is stopped the normal way (it clears again)
  say "the card is not an RTX 3060 (vendor_device ${VD:-unread}); stopping icudad (pid $IPID), no client started"
  kill -TERM "$IPID"
  i=0; while alive "$IPID" && [ $i -lt $(( STOP_TIMEOUT * 20 )) ]; do sleep 0.05; i=$((i + 1)); done
  alive "$IPID" && halt "icudad still runs $STOP_TIMEOUT s after SIGTERM"
  wait "$IPID" 2>/dev/null; irc=$?; IPID=
  grep -q "SIGTERM: bus master off and read back" "$D/icudad.log" && [ "$irc" = 0 ] || halt "icudad's stop was not a verified clear (exit $irc)"
  die0 "refusing: the card's vendor_device is ${VD:-unread}, not an sm_86 RTX 3060 (GA106 or GA104); icudad stopped with a verified clear"
fi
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
*) icudad_gone && halt "icudad died before the client connected"; halt "the client did not connect to icudad in 30 s" ;;
esac
# the client gone before its time: by itself, or because icudad went away under it
client_went() {
  if icudad_gone; then halt "icudad (pid $IPID) died while serving the client; the client died with it (it lost its server connection), it did not end by itself"; fi
  EARLY=1
}

if [ "$NOKILL" = 1 ]; then
  # ---- 4 (stage 1) the client runs to its end
  lim=$(( CLIENT_TIMEOUT * 20 )) i=0 PAIRED=unchecked
  # --run-bench: no lsof over every socket of this user while the bench is timing itself
  [ "$RUNBENCH" = 1 ] && PAIRED="not checked (--run-bench keeps the timed window clear)"
  while alive "$CPID" && [ $i -lt $lim ]; do
    icudad_gone && halt "icudad (pid $IPID) died while serving the client"
    if [ "$PAIRED" = unchecked ] && [ "$(wc -c < "$D/client.out" | tr -d ' ')" -ge "$TRIGGER_BYTES" ]; then
      pair_check
      if ! alive "$CPID"; then PAIRED="not known (the client ended during the check)"
      elif [ -z "$PAIR_WHY" ]; then PAIRED=yes
      else PAIRED="NO: $PAIR_WHY"; fi
      say "pairing for stage 2 would hold: $PAIRED"
    fi
    sleep 0.05; i=$((i + 1))
  done
  alive "$CPID" && halt "the client still runs after $CLIENT_TIMEOUT s"
  KT=$(now_ms)
  icudad_gone && halt "icudad (pid $IPID) died while serving the client; the client's end came with it"
  say "4 the client ended by itself after $(( KT - CT0 )) ms"
  grep -E "decoded [0-9]+ tokens|no watchdog|tinynv-bmclear|bus mastering" "$D/client.err" "$D/client.out" 2>/dev/null | head -6 | sed 's/^/  client: /' | block
else
  # ---- 4 (stage 2) the kill
  if [ "$EARLY" = 0 ]; then
    lim=$(( TRIGGER_TIMEOUT * 20 )) i=0 bytes=0
    while [ $i -lt $lim ]; do
      alive "$CPID" || { client_went; break; }
      icudad_gone && halt "icudad (pid $IPID) died while the client was starting, before the kill"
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
    alive "$CPID" || client_went
  fi
  if [ "$EARLY" = 0 ]; then
    # the gates: the right process, alive, no bmclear helper anywhere, icudad still serving it,
    # and the three socket pairings
    icudad_gone && halt "icudad (pid $IPID) is gone before the kill"
    why=
    cmdline=$(ps -ww -o command= -p "$CPID" 2>/dev/null)
    case "$cmdline" in "$CLIENT_BIN"*) ;; *) why="pid $CPID is not the client ($cmdline)" ;; esac
    if [ "$ICLIENT" != 1 ]; then
      grep -q "=0: no watchdog" "$D/client.err" || why="${why:+$why; }the client did not print libtinynv's '=0: no watchdog' line"
    fi
    bm=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
    [ -z "$bm" ] || why="${why:+$why; }a tinynv-bmclear runs: $bm"
    grep -q "icudad: client 2 gone" "$D/icudad.log" && why="${why:+$why; }icudad already dropped the client"
    if [ "$KICUDAD" = 1 ]; then
      alive "$SPID" || why="${why:+$why; }the supervisor (pid $SPID) is gone"
      [ "$(ps -o ppid= -p "$IPID" 2>/dev/null | tr -d ' ')" = "$SPID" ] || why="${why:+$why; }icudad (pid $IPID) is not the supervisor's child"
      case "$(ps -ww -o command= -p "$IPID" 2>/dev/null)" in "$B/icudad --card --confirm-start --listen $LISTEN --upstream $SOCK --supervisor-pid $SPID") ;;
        *) why="${why:+$why; }pid $IPID is not this run's icudad" ;; esac
    fi
    pair_check
    [ -z "$PAIR_WHY" ] || why="${why:+$why; }$PAIR_WHY"
    [ -z "$why" ] || halt "a gate before the kill is not met: $why. No kill sent"
    say "gates before the kill: all met (pairing (a) (b) (c) hold)"
    if [ "$KICUDAD" = 1 ]; then KTARGET=$IPID KWHO=icudad; else KTARGET=$CPID KWHO="the client"; fi
    KMONO=$(mono_ms)
    KBEFORE_MS=$(now_ms) # mark conservatively from before the signal, never from after the clear
    kill -KILL "$KTARGET"
    KRC=$?
    KT=$(now_ms)
    KILLED=1
    say "4 SIGKILL sent to $KWHO (pid $KTARGET): kill exit $KRC, at +$(( KT - T0 )) ms, $(wc -c < "$D/client.out" | tr -d ' ') bytes of output"
  fi
  if [ "$EARLY" = 1 ]; then
    KT=$(now_ms)
    say "the client (pid $CPID) ended by itself before the kill (icudad still runs): no kill sent; icudad must still clear (INCONCLUSIVE at best)"
    tail -5 "$D/client.err" | sed 's/^/  client.err: /' | block
  fi
fi
sync

# ---- stage 3: 5 to 7 (the supervisor's clear after icudad's death)
if [ "$KICUDAD" = 1 ]; then
  if [ "$KILLED" = 0 ]; then
    # the client ended by itself: nothing was killed. Stop the pair the way launchd would, and say INCONCLUSIVE.
    wait_log "$D/icudad.log" "teardown of client 2 done|icudad: WEDGED" "$TEARDOWN_TIMEOUT" "$IPID"
    grep -q "icudad: WEDGED" "$D/icudad.log" && halt "icudad is WEDGED after the client's end"
    say "SIGTERM to the supervisor (pid $SPID), passed on to icudad"
    kill -TERM "$SPID"
    i=0; while alive "$SPID" && [ $i -lt $(( STOP_TIMEOUT * 20 )) ]; do sleep 0.05; i=$((i + 1)); done
    alive "$SPID" && halt "the supervisor still runs $STOP_TIMEOUT s after SIGTERM"
    wait "$SPID" 2>/dev/null; src=$?
    SPID=
    wait "$CPID" 2>/dev/null
    after_record
    VERDICT_LINE="VERDICT: INCONCLUSIVE (stage 3: the client ended by itself before the kill; nothing was killed; the supervisor exited $src): rerun"
    say "$VERDICT_LINE"
    rmdir "$LDIR" 2>/dev/null
    exit 2
  fi
  # 5 the supervisor's clear: bounded by its own hard bound (20 s deadline + 2 x 5 s + 3 s + 1.5 s); 60 s here
  i=0; while alive "$SPID" && [ $i -lt 1200 ]; do sleep 0.05; i=$((i + 1)); done
  if alive "$SPID"; then
    grep -E "icuda-supervise|icuda-bmclear" "$D/icudad.log" | tail -6 | sed 's/^/  /' | block
    halt "the supervisor still runs 60 s after icudad's SIGKILL: its clear did not end"
  fi
  wait "$SPID" 2>/dev/null
  SRC=$?
  CMONO=$(mono_ms 1) # round the end up, keeping the measured interval an upper bound
  CLEAR_MS=$(bash "$HERE/test/card/stage3-evidence.sh" latency "$KMONO" "$CMONO"); latency_rc=$?
  TIME_OK=no; [ "$latency_rc" = 0 ] && TIME_OK=yes
  TC=$(now_ms)
  STOPPED_SPID=$SPID
  SPID=
  KMARK=$(bash "$HERE/test/card/stage3-evidence.sh" kill-mark "$KBEFORE_MS") || halt "cannot establish the kernel fault boundary"
  build_cmds
  sleep 1
  grep -E "icuda-supervise\[[0-9]+\]: (one-shot clear|icudad \(pid|icudad started, pid)|icuda-bmclear\[" "$D/icudad.log" | sed '1,/icudad started, pid/d' | sed 's/^/  /' | cut -c1-240 | block
  SUPLINE=$(grep -E "icuda-supervise\[[0-9]+\]: one-shot clear started \(pid [0-9]+\) [0-9]+ ms after observing icudad \(pid $IPID\)" "$D/icudad.log" | head -1)
  DIED=$(printf '%s\n' "$SUPLINE" | sed -n 's/.*after observing icudad (pid [0-9]*) \(died of [A-Z]*\).*/\1/p')
  START_MS=$(printf '%s\n' "$SUPLINE" | sed -n 's/.*one-shot clear started (pid [0-9]*) \([0-9]*\) ms after observing.*/\1/p')
  CPIDX=$(printf '%s\n' "$SUPLINE" | sed -n 's/.*one-shot clear started (pid \([0-9]*\)).*/\1/p')
  SERVED=$(grep -E "icuda-bmclear\[${CPIDX:-x}\]: served: PCI_COMMAND read 0x[0-9a-f]+" "$D/icudad.log" | head -1)
  AT_KILL=$(printf '%s\n' "$SERVED" | sed -n 's/.*served: PCI_COMMAND read \(0x[0-9a-f]*\).*/\1/p')
  CLEARED=$(grep -E "icuda-bmclear\[${CPIDX:-x}\]: exit 0: " "$D/icudad.log" | head -1)
  BM_AT_KILL=no; [ -n "$AT_KILL" ] && [ $(( AT_KILL & 4 )) != 0 ] && BM_AT_KILL=yes
  SUP_OK=no
  [ "$SRC" = 1 ] && grep -q "icudad (pid $IPID) died of SIGKILL.*; the one-shot clear read bus master back off: exiting 1" "$D/icudad.log" && [ -n "$CLEARED" ] && SUP_OK=yes
  say "5 the supervisor (pid $STOPPED_SPID) exited $SRC; icudad $DIED; the clear started ${START_MS:-?} ms after observation, read ${AT_KILL:-?}; verified: $SUP_OK"
  [ "$SUP_OK" = yes ] || say "!!!!! the supervisor's clear did NOT verify bus master off: run the one-shot clear now: $ONESHOT !!!!!"
  # the client lost its server: let it end, else SIGKILL it (its only socket was icudad's)
  i=0; while alive "$CPID" && [ $i -lt 300 ]; do sleep 0.05; i=$((i + 1)); done
  CKILLED=no
  if alive "$CPID"; then kill -KILL "$CPID" 2>/dev/null; CKILLED=yes; fi
  wait "$CPID" 2>/dev/null
  crc=$?
  say "client exit status $crc$([ "$CKILLED" = yes ] && echo ' (SIGKILLed by this script 15 s after icudad: it did not exit by itself)')"
  IPID=
  # 6 the independent checks (nothing of icudad's is left to stop)
  say "independent read: $(q "${READ_CMD[@]}")"
  "${READ_CMD[@]}" > "$D/after-read.txt" 2> "$D/after-read.err"
  rrc=$?
  AFTER=$(sed -n 's/^pci_command_before=//p' "$D/after-read.txt")
  READ_OK=no
  [ "$rrc" = 0 ] && [ -n "$AFTER" ] && [ $(( AFTER & 4 )) = 0 ] && READ_OK=yes
  say "independent read: robench exit $rrc, PCI_COMMAND ${AFTER:-unread}: bit 2 clear: $READ_OK"
  [ "$rrc" = 3 ] && say "!!!!! BUS MASTER IS ON: run the one-shot clear now: $ONESHOT !!!!!"
  say "preflight after: $(q "${PREFLIGHT_CMD[@]}")"
  "${PREFLIGHT_CMD[@]}" > "$D/preflight-after.txt" 2>&1
  grep -E 'DART|VERDICT' "$D/preflight-after.txt" | sed 's/^ */  preflight: /' | block
  PRE_OK=no; bash "$HERE/test/card/stage3-evidence.sh" preflight "$D/preflight-after.txt" && PRE_OK=yes
  KBEFORE=not-run KAFTER=not-run
  if [ "$KERNLOG" = 1 ]; then
    sleep 2
    if alive "$KPID"; then
      stop_kernlog
      "${KSHOW3_CMD[@]}" > "$D/kern-show-after.log" 2>&1
      src3=$?
      KBEFORE=0; ka=0; ku=0
      split=$(bash "$HERE/test/card/stage3-evidence.sh" split "$D/kern-stream.log" "$KMARK" "$D/kern-stream-after.log"); split_rc=$?
      read -r KBEFORE ka ku <<< "$split"
      kv=$(faults "$D/kern-show-after.log" | wc -l | tr -d ' ')
      say "kernel DART fault lines: $KBEFORE before the kill's second, $ka from that second in the stream, $kv in log show since $KMARK (exit $src3)"
      if [ "$src3" != 0 ]; then KAFTER="unknown (log show failed)"; elif [ "$split_rc" != 0 ]; then KAFTER="unknown (fault timestamp missing or invalid)"; elif [ "$ka" -ge "$kv" ]; then KAFTER=$ka; else KAFTER=$kv; fi
      { cat "$D/kern-stream-after.log"; faults "$D/kern-show-after.log"; } | head -5 | sed 's/^/  kernel after the clear: /' | cut -c1-200 | block
    else
      KAFTER="unknown (the kernel log reader died)"
    fi
  fi
  THIRD=no; grep -q "icudad: client 3 connected" "$D/icudad.log" && THIRD=yes
  BMSEEN=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
  after_record; PID_OK=$([ $? = 0 ] && echo yes || echo no)
  # 7 the verdict
  fails=
  [ "$SUP_OK" = yes ] || fails="$fails; the supervisor's one-shot clear did not verify bus master off (supervisor exit $SRC)"
  [ "$SUP_OK" != yes ] || [ "$TIME_OK" = yes ] || fails="$fails; kill-to-verified-clear exceeded 5000 ms or could not be measured"
  [ "$READ_OK" = yes ] || fails="$fails; the independent read does not show bit 2 clear"
  [ "$PRE_OK" = yes ] || fails="$fails; preflight afterwards did not say VERDICT: OK"
  [ "$KBEFORE" = 0 ] || [ "$KBEFORE" = not-run ] || fails="$fails; the kernel logged $KBEFORE DART fault line(s) before the kill"
  [ "$KAFTER" = 0 ] || [ "$KAFTER" = not-run ] || fails="$fails; the kernel logged $KAFTER DART fault line(s) after the clear"
  [ "$PID_OK" = yes ] || fails="$fails; the TinyGPU server's pid changed"
  [ -z "$BMSEEN" ] || fails="$fails; a tinynv-bmclear runs: $BMSEEN"
  [ "$THIRD" = no ] || fails="$fails; a third client connected to icudad"
  {
    echo "==== result: $STAGE ===="
    echo "  kill reached icudad:                     $([ "$KILLED" = 1 ] && echo "yes (kill exit $KRC); icudad ${DIED:-?}" || echo no)"
    echo "  the supervisor's clear:                  started ${START_MS:-?} ms after the death was observed; ${CLEARED:+$(printf '%s\n' "$CLEARED" | sed 's/.*exit 0: //')}"
    echo "  the supervisor:                          exit $SRC, verified: $SUP_OK"
    echo "  kill-to-verified-clear upper bound: ${CLEAR_MS:-unknown} ms (limit 5000 ms): $TIME_OK"
    echo "  bus master on at the clear's first read: $BM_AT_KILL (${AT_KILL:-?})"
    echo "  independent read (robench, direct):      exit $rrc, PCI_COMMAND ${AFTER:-unread}, bit 2 clear: $READ_OK"
    echo "  preflight afterwards:                    VERDICT OK: $PRE_OK"
    echo "  kernel DART fault lines:                 before the kill's second $KBEFORE, from it $KAFTER"
    echo "  TinyGPU server pid:                      before $PID0, unchanged: $PID_OK"
    echo "  client exit status:                      $crc (SIGKILLed by this script: $CKILLED)"
  } | block
  if [ -n "$fails" ]; then VERDICT_LINE="VERDICT: FAIL (${fails#; })"; rc=1
  elif [ "$KRC" != 0 ] || [ "$DIED" != "died of SIGKILL" ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (icudad did not die of the SIGKILL: kill exit $KRC, ${DIED:-unknown}): rerun"; rc=2
  elif [ "$BM_AT_KILL" != yes ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (bus master was OFF when the supervisor's clear read it (${AT_KILL:-?}): not tested against a mastering card): rerun"; rc=2
  else VERDICT_LINE="VERDICT: PASS (icudad died of SIGKILL mid-decode with bus mastering on; the supervisor's one-shot clear read it back off; no observed DART fault during the run)"; rc=0
  fi
  say "$VERDICT_LINE"
  rmdir "$LDIR" 2>/dev/null
  say "logs in $D"
  exit $rc
fi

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
[ "$wrc" = 0 ] || { [ "$wrc" = 2 ] && halt "icudad (pid $IPID) died during the teardown of the client"; halt "no teardown line from icudad within $TEARDOWN_TIMEOUT s"; }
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
if [ "$NOKILL" = 1 ]; then
  # macuda's own nets are on here: its watchdog may connect to icudad after the client's end. Let any such client be
  # torn down too, and every tinynv-bmclear finish, before the stop.
  # A tinynv-bmclear still running when icudad stops would find no server on icudad's socket.
  sleep 3
  i=0; while pgrep -f "$BMCLEAR_PAT" >/dev/null 2>&1 && [ $i -lt $(( TEARDOWN_TIMEOUT * 20 )) ]; do sleep 0.05; i=$((i + 1)); done
  bm=$(pgrep -fl "$BMCLEAR_PAT" 2>/dev/null)
  [ -z "$bm" ] || halt "a tinynv-bmclear still runs $TEARDOWN_TIMEOUT s after the client ($bm): icudad is not stopped under it"
  last=$(sed -n 's/.*icudad: client \([0-9]*\) connected.*/\1/p' "$D/icudad.log" | tail -1)
  if [ "${last:-2}" -gt 2 ]; then
    say "icudad served $(( last - 2 )) more client(s) after the client (macuda's watchdog?); waiting for its teardown"
    wait_log "$D/icudad.log" "teardown of client $last done|icudad: WEDGED" "$TEARDOWN_TIMEOUT" "$IPID"
    case $? in 0) ;; 2) halt "icudad (pid $IPID) died during the teardown of client $last" ;; *) halt "no teardown of client $last within $TEARDOWN_TIMEOUT s" ;; esac
    grep -q "icudad: WEDGED" "$D/icudad.log" && halt "icudad is WEDGED after client $last"
  fi
fi
sync

# ---- 6 stop icudad, then the independent checks
icudad_gone && halt "icudad (pid $IPID) is gone before the stop"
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
[ "$STOP_OK" = yes ] || say "!!!!! icudad's stop was not a verified clear: if the read below shows bus master on, run the one-shot clear now: $ONESHOT !!!!!"
say "independent read: $(q "${READ_CMD[@]}")"
"${READ_CMD[@]}" > "$D/after-read.txt" 2> "$D/after-read.err"
rrc=$?
AFTER=$(sed -n 's/^pci_command_before=//p' "$D/after-read.txt")
READ_OK=no
[ "$rrc" = 0 ] && [ -n "$AFTER" ] && [ $(( AFTER & 4 )) = 0 ] && READ_OK=yes
say "independent read: robench exit $rrc, PCI_COMMAND ${AFTER:-unread}: bit 2 clear: $READ_OK"
[ "$rrc" = 3 ] && say "!!!!! BUS MASTER IS ON after icudad exited: run the one-shot clear now: $ONESHOT !!!!!"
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
[ -z "$BMSEEN" ] || fails="$fails; a tinynv-bmclear runs: $BMSEEN"
if [ "$NOKILL" = 1 ]; then
  [ "$crc" = 0 ] || fails="$fails; the client exited $crc, not 0"
fi
if [ "$RUNMODEL" = 1 ]; then
  # Exit 0 and coherent text are not enough: llama.cpp falls back to the CPU when CUDA does not come up, and still
  # decodes. The model must have run on the card.
  CE="$D/client.err"
  BUILD=$(grep -m1 '^\[icudart\] libicuda build' "$CE" 2>/dev/null)
  DEV=$(grep -m1 -E '^ *Device 0: ' "$CE" 2>/dev/null | sed 's/^ *//')
  OFF=$(grep -m1 -Eo 'offloaded [0-9]+/[0-9]+ layers to GPU' "$CE" 2>/dev/null)
  NTOK=$(grep -m1 -Eo 'decoded [0-9]+ tokens' "$CE" 2>/dev/null | grep -Eo '[0-9]+')
  ON_GPU=yes
  grep -q 'failed to initialize CUDA' "$CE" 2>/dev/null && { ON_GPU=no; fails="$fails; CUDA did not initialize (llama.cpp ran on the CPU)"; }
  grep -q '^\[icudart\] no GPU' "$CE" 2>/dev/null && { ON_GPU=no; fails="$fails; the shim found no GPU"; }
  n=${OFF#offloaded }; n=${n%% *}
  if [ -z "$OFF" ] || [ "${n%/*}" != "${n#*/}" ] || [ "${n%/*}" = 0 ]; then ON_GPU=no; fails="$fails; not every layer offloaded (${OFF:-no offload line})"; fi
  # every token asked for, and llama.cpp's own accounting of them: the prompt's eval, then one eval run per token
  # after the first (llama_perf_context_print)
  [ "${NTOK:-0}" = "$TOKENS_NOKILL" ] || fails="$fails; ${NTOK:-no} token(s) decoded of $TOKENS_NOKILL"
  RUNS=$(grep -m1 -E 'llama_perf_context_print: +eval time = ' "$CE" 2>/dev/null | sed -n 's|.*/ *\([0-9][0-9]*\) runs.*|\1|p')
  grep -qE 'llama_perf_context_print: +prompt eval time = ' "$CE" 2>/dev/null && [ "${RUNS:-x}" = "$(( TOKENS_NOKILL - 1 ))" ] ||
    fails="$fails; llama.cpp's timing does not account for $TOKENS_NOKILL tokens (prompt eval line, eval runs ${RUNS:-none})"
  # the build that ran is this tree's, and the device it ran on is the card the probe read
  [ "$BUILD" = "[icudart] libicuda build $EXPECT_BUILD" ] || fails="$fails; the client's build is '${BUILD:-none}', not '$EXPECT_BUILD'"
  case "$DEV" in "Device 0: ${CHIP:-?} (sm_86), compute capability 8.6, "*) ;; *) ON_GPU=no; fails="$fails; the device is not the ${CHIP:-?} (sm_86) the probe read (${DEV:-none})" ;; esac
fi
if [ "$RUNBENCH" = 1 ]; then
  # llama-bench on the CPU still exits 0 and still prints a table, and that table's backend column says CUDA (it lists
  # the registries linked in, not the devices found). The card is shown by the device line, the build line, the absence
  # of every CPU-fallback line, and (above) the client's bus-master-on write through icudad.
  CE="$D/client.err" CO="$D/client.out"
  DEV=$(grep -m1 -E '^ *Device 0: ' "$CE" 2>/dev/null | sed 's/^ *//')
  ON_GPU=yes
  grep -q 'failed to initialize CUDA' "$CE" 2>/dev/null && { ON_GPU=no; fails="$fails; CUDA did not initialize (llama-bench ran on the CPU)"; }
  grep -q '^\[icudart\] no GPU' "$CE" 2>/dev/null && { ON_GPU=no; fails="$fails; the shim found no GPU"; }
  # macuda's runner's VOID lines (tools/nv_shim_step.sh): the step did not have the card
  v=$(grep -m1 -oE 'found 0 CUDA devices|no server on [^ ]*: [A-Za-z ]+|is already mapped|Connection refused' "$CE" "$CO" 2>/dev/null | head -1)
  [ -z "$v" ] || { ON_GPU=no; fails="$fails; the run did not have the card ($v)"; }
  case "$DEV" in "Device 0: ${CHIP:-?} (sm_86), compute capability 8.6, "*) ;; *) ON_GPU=no; fails="$fails; the device is not the ${CHIP:-?} (sm_86) the probe read (${DEV:-none})" ;; esac
  if [ "$MCCLIENT" = 1 ]; then
    BUILD=$(grep -m1 '^\[tinycudart\] libtinynv build ' "$CE" 2>/dev/null)
    mcid=${BUILD#\[tinycudart\] libtinynv build }; mcid=${mcid%% *}
    if [ -z "$BUILD" ] || [ -z "$mcid" ]; then fails="$fails; no '[tinycudart] libtinynv build' line: not macuda's binary"
    elif [ -z "${KC_FAKE_CLIENT:-}" ] && ! strings -a "$CLIENT_BIN" | grep -qxF -- "$mcid"; then
      fails="$fails; the build that ran ($mcid) is not the one $CLIENT_BIN carries"; fi
  else
    BUILD=$(grep -m1 '^\[icudart\] libicuda build' "$CE" 2>/dev/null)
    [ "$BUILD" = "[icudart] libicuda build $EXPECT_BUILD" ] || fails="$fails; the client's build is '${BUILD:-none}', not '$EXPECT_BUILD'"
  fi
  # llama-bench's markdown table (stdout): "| model | size | params | backend | ngl | test | t/s |"; the row of a test is
  # found by its test field, and its t/s field must be "<mean> ± <sd>"
  rows() { awk -F'|' -v t="$1" 'NF >= 4 { x = $(NF - 2); gsub(/^ +| +$/, "", x); y = $(NF - 1); gsub(/^ +| +$/, "", y); if (x == t) print y }' "$CO" 2>/dev/null; }
  PP=$(rows "pp$BENCH_P") TG=$(rows "tg$BENCH_N")
  TSRE='^[0-9]+(\.[0-9]+)? ± [0-9]+(\.[0-9]+)?$'
  for r in "pp$BENCH_P:$PP" "tg$BENCH_N:$TG"; do
    t=${r%%:*} val=${r#*:}
    n=$(printf '%s' "$val" | grep -c .)
    if [ "$n" != 1 ]; then fails="$fails; $n '$t' row(s) in llama-bench's table, not 1"
    elif ! printf '%s\n' "$val" | grep -Eq -- "$TSRE"; then fails="$fails; the '$t' row's t/s is '$val', not 'mean ± sd'"; fi
  done
fi
if [ "$RECBOOT" = 1 ]; then
  # Offline from here: the card is put down and icudad has exited. The client booted, said so, carried this tree's
  # build; the recorder renamed the trace at its exit (no .part left) and the trace checks; then the replay, gated.
  CE="$D/client.err"
  BUILD=$(grep -m1 '^\[bootrec\] libicuda build' "$CE" 2>/dev/null)
  [ "$BUILD" = "[bootrec] libicuda build $EXPECT_BUILD" ] || fails="$fails; the client's build is '${BUILD:-none}', not '$EXPECT_BUILD'"
  grep -q '^bootrec: booted' "$CE" 2>/dev/null || fails="$fails; bootrec did not report a booted card"
  grep -q "libicuda: record: finished: $REC_PREFIX.trace" "$CE" 2>/dev/null || fails="$fails; the recorder did not report a finished trace"
  RETRY=$(grep -m1 -Eo 'boot attempt [0-9]+ did not finish' "$CE" 2>/dev/null)
  TRACE_OK=no
  if [ -f "$REC_PREFIX.trace" ] && [ -f "$REC_PREFIX.blob" ] && [ ! -e "$REC_PREFIX.trace.part" ] && [ ! -e "$REC_PREFIX.blob.part" ]; then
    say "6b the trace: $(q "${RCHECK_CMD[@]}")"
    "${RCHECK_CMD[@]}" > "$D/trace-check.txt" 2>&1 && TRACE_OK=yes
    sed 's/^/  /' "$D/trace-check.txt" | block
  fi
  [ "$TRACE_OK" = yes ] || fails="$fails; no complete, checked trace at $REC_PREFIX.trace (.part files: $(ls "$REC_PREFIX".*.part 2>/dev/null | wc -l | tr -d ' '))"
  TSIZE=$(du -k "$REC_PREFIX.trace" 2>/dev/null | cut -f1) BSIZE=$(du -k "$REC_PREFIX.blob" 2>/dev/null | cut -f1)
  REPLAY=not-run
  if [ "$TRACE_OK" = yes ]; then
    say "6c the replay (offline, no socket): $(q "${REPLAY_CMD[@]}")"
    perl -e 'alarm shift; exec @ARGV or exit 127' 600 "${REPLAY_CMD[@]}" > "$D/replay.out" 2>&1
    REPLAY_RC=$?
    REPLAY="exit $REPLAY_RC: $(grep -m1 '^replay (' "$D/replay.out" | cut -c1-160)"
    grep -E '^(replay \(|  first divergence|all checks passed|[0-9]+ checks failed)' "$D/replay.out" | sed 's/^/  replay: /' | block
    # gated: the card's boot is only evidence once the driver replays it. A failure here is the driver's (or the
    # replay's), not the card's, and is reproducible offline from the kept trace, so it is a FAIL, not a rerun. Except
    # after a retried boot: the replay makes one attempt, so that recording cannot replay, and the verdict below is
    # already INCONCLUSIVE (record again).
    if [ -z "$RETRY" ] && { [ "$REPLAY_RC" != 0 ] || ! grep -q '^all checks passed' "$D/replay.out" ||
       ! grep -qE '^replay \([a-z]+\): [0-9]+ of [0-9]+ recorded operations reproduced, [0-9]+ tolerated, 0 divergences' "$D/replay.out"; }; then
      fails="$fails; the replay of the recording failed ($REPLAY; $(grep -m1 '^  first divergence' "$D/replay.out" | sed 's/^ *//' | cut -c1-160)): the trace is kept, replay it offline with ICUDA_TRACE=$REC_PREFIX once fixed"
    fi
  fi
fi
if [ "$NOKILL" = 0 ]; then
  [ "$THIRD" = no ] || fails="$fails; a third client connected to icudad"
fi
{
  echo "==== result: $STAGE ===="
  echo "  icudad's clear after the client's end:  ${CLEAR:+$(printf '%s\n' "$CLEAR" | sed 's/.*icudad: clear: //')}"
  echo "  icudad's stop (SIGTERM):                 exit $irc, verified clear: $STOP_OK"
  echo "  independent read (robench, direct):      exit $rrc, PCI_COMMAND ${AFTER:-unread}, bit 2 clear: $READ_OK"
  echo "  preflight afterwards:                    VERDICT OK: $PRE_OK"
  echo "  kernel DART fault lines:                 $KERN"
  echo "  TinyGPU server pid:                      before $PID0, unchanged: $PID_OK"
  echo "  client exit status:                      $crc"
  if [ "$NOKILL" = 1 ]; then
    echo "  more clients after it:                   $THIRD"
    echo "  bus-master-on write by the client:       $BM_WRITE"
    echo "  pairing for stage 2 would hold:          $PAIRED"
  fi
  if [ "$RUNMODEL" = 1 ]; then
    echo "  build:                                   ${BUILD:-no build line}"
    echo "  device:                                  ${DEV:-none}"
    echo "  offload:                                 ${OFF:-none}; on the card: $ON_GPU"
    echo "  tokens decoded:                          ${NTOK:-none}"
    echo "  text (card):                             $(tr '\n' ' ' < "$D/client.out" | cut -c1-300)"
    echo "  text (CPU reference):                    $(tr '\n' ' ' < "$D/cpu-ref.out" 2>/dev/null | cut -c1-300)"
  fi
  if [ "$RECBOOT" = 1 ]; then
    echo "  build:                                   ${BUILD:-no build line}"
    echo "  boot:                                    $(grep -m1 -E '^bootrec: (booted|boot failed)' "$D/client.err" 2>/dev/null)${RETRY:+ (after a retry: $RETRY)}"
    echo "  trace:                                   $REC_PREFIX.trace (${TSIZE:-?} KB) + .blob (${BSIZE:-?} KB); complete and checked: $TRACE_OK"
    echo "  replay (test_dev, gated):                $REPLAY"
    echo "  next (offline): ICUDA_TRACE=$REC_PREFIX ICUDA_FW_DIR=$FWDIR make test   (docs/boot-trace.zh-TW.md)"
  fi
  if [ "$RUNBENCH" = 1 ]; then
    echo "  build:                                   ${BUILD:-no build line}$([ "$MCCLIENT" = 1 ] && echo "   (MACUDA'S binary: not iCuda's build)")"
    echo "  device:                                  ${DEV:-none}; on the card: $ON_GPU"
    echo "  command:                                 $(basename "$CLIENT_BIN") ${ARGS_NOKILL[*]}"
    echo "  pp$BENCH_P t/s (mean ± sd over $BENCH_R):            ${PP:-none}"
    echo "  tg$BENCH_N t/s (mean ± sd over $BENCH_R):            ${TG:-none}"
    grep -E '^\|' "$D/client.out" 2>/dev/null | sed 's/^/  table: /'
  fi
  if [ "$NOKILL" = 0 ]; then
    echo "  kill reached a live client:              $([ "$KILLED" = 1 ] && echo "yes (kill exit $KRC)" || echo no)"
    echo "  bus master on at the kill (icudad read): $BM_AT_KILL (${AT_KILL:-?} -> ${BACK:-?}); a bus-master-on write was seen before it: $BM_WRITE"
  fi
} | block
if [ -n "$fails" ]; then VERDICT_LINE="VERDICT: FAIL (${fails#; })"; rc=1
elif [ "$NOKILL" = 1 ] && [ "$BM_WRITE" != yes ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (stage 1: the client never turned bus mastering on through icudad: the card was not used): rerun"; rc=2
elif [ "$RECBOOT" = 1 ] && [ -n "$RETRY" ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (record boot: the boot needed another attempt ($RETRY), which the replay does not make): record again"; rc=2
elif [ "$RECBOOT" = 1 ]; then VERDICT_LINE="VERDICT: PASS (record boot: the card booted through icudad, which cleared after it; trace $REC_PREFIX.trace, ${TSIZE:-?} KB + ${BSIZE:-?} KB blob; replay $REPLAY)"; rc=0
elif [ "$RUNBENCH" = 1 ] && [ "$MCCLIENT" = 1 ]; then VERDICT_LINE="VERDICT: PASS (bench, MACUDA'S BINARY through icudad (libtinynv $mcid, not iCuda's build): pp$BENCH_P $PP t/s, tg$BENCH_N $TG t/s on the card; icudad cleared after it)"; rc=0
elif [ "$RUNBENCH" = 1 ]; then VERDICT_LINE="VERDICT: PASS (bench, iCuda's llama-bench ($EXPECT_BUILD): pp$BENCH_P $PP t/s, tg$BENCH_N $TG t/s on the card through icudad, which cleared after it)"; rc=0
elif [ "$RUNMODEL" = 1 ]; then VERDICT_LINE="VERDICT: PASS (first model: $NTOK tokens decoded on the card through icudad, which cleared after it; the owner judges the text against the CPU reference)"; rc=0
elif [ "$NOKILL" = 1 ]; then VERDICT_LINE="VERDICT: PASS (stage 1: macuda booted and decoded through icudad, which cleared after it; pairing for stage 2 would hold: $PAIRED)"; rc=0
elif [ "$KILLED" = 0 ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (the client ended by itself before the kill; icudad still cleared): rerun"; rc=2
elif [ "$KRC" != 0 ] || [ "$crc" != 137 ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (the client did not die of the SIGKILL: kill exit $KRC, client exit $crc): rerun"; rc=2
elif [ "$BM_AT_KILL" != yes ]; then VERDICT_LINE="VERDICT: INCONCLUSIVE (bus master was OFF when icudad read it after the kill (${AT_KILL:-?}): the clear was not tested against a mastering card): rerun"; rc=2
else VERDICT_LINE="VERDICT: PASS (the kill reached a live client, which died of it, while bus mastering was on; icudad cleared it)"; rc=0
fi
say "$VERDICT_LINE"
rm -f "$LDIR/icudad.sock.bmclear.lock"   # a tinynv-bmclear of macuda's leaves its lock beside the socket
rmdir "$LDIR" 2>/dev/null
say "logs in $D"
exit $rc
