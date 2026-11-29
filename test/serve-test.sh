#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/.." && pwd -P)
S=$R/examples/llama-server/serve.sh
T=$(mktemp -d "/private/tmp/serve-test.XXXXXX") || exit 2
mine=()
cleanup() {
  for p in "${mine[@]}"; do { kill -KILL "$p"; wait "$p"; } 2>/dev/null; done
  for f in "$T"/*/pid; do [ -f "$f" ] && kill -KILL "$(cat "$f")" 2>/dev/null; done
  rm -rf -- "$T"
}
trap cleanup EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; fi; }

mkdir -p "$T/home" "$T/bin" "$T/logs"
{ printf '#!/usr/bin/python3 -I\n'; cat "$R/test/serve-stub.py"; } > "$T/bin/stub-server"
chmod +x "$T/bin/stub-server"
: > "$T/model.gguf"
/usr/bin/python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])' "$T/sock"
printf '#!/bin/sh\necho "-- stub preflight --"\necho "VERDICT: OK to proceed (one GPU step at a time)"\n' > "$T/pf-ok"
printf '#!/bin/sh\necho "VERDICT: ABORT - do not touch the GPU [stub]"\nexit 1\n' > "$T/pf-abort"
printf '#!/bin/sh\necho "VERDICT: OK to proceed (one GPU step at a time)"\necho "trailing line"\n' > "$T/pf-notlast"
printf '#!/bin/sh\necho "VERDICT: OK to proceed (one GPU step at a time)"\nexit 1\n' > "$T/pf-rc"
free_port() { /usr/bin/python3 -I -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
P1=$(free_port); P2=$(free_port); while [ "$P2" = "$P1" ]; do P2=$(free_port); done

srv() {
  local d=$1; shift
  mkdir -p "$T/$d"
  env -i HOME="$T/home" PATH=/usr/bin:/bin LLAMA_SERVER="$T/bin/stub-server" MODEL="$T/model.gguf" \
    TINYNV_SOCKET="$T/sock" ICUDA_PREFLIGHT="$T/pf-ok" ICUDA_LOG_DIR="$T/logs/$d" PORT="$P1" \
    ICUDA_CLIENT_PGREP='^no-such-process-serve-test$' START_TIMEOUT=20 STOP_TIMEOUT=10 STUB_DIR="$T/$d" "$@"
}
alive() { kill -0 "$1" 2>/dev/null; }
stubpid() { cat "$T/$1/pid" 2>/dev/null; }

srv stub0 TINYNV_SOCKET="$T/no-sock" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "socket not found" "$T/o" && [ ! -e "$T/stub0/args" ]' "refuses without the service socket (rc $rc)"
srv stub0 MODEL="$T/none.gguf" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "model not found" "$T/o" && [ ! -e "$T/stub0/args" ]' "refuses without the model (rc $rc)"
srv stub0 LLAMA_SERVER="$T/bin/none" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "llama-server not found" "$T/o" && [ ! -e "$T/stub0/args" ]' "refuses without the binary (rc $rc)"
for p in abort notlast rc; do
  srv stub0 ICUDA_PREFLIGHT="$T/pf-$p" sh "$S" start > "$T/o" 2>&1; rc=$?
  check '[ "$rc" != 0 ] && grep -q "preflight did not end in VERDICT: OK" "$T/o" && [ ! -e "$T/stub0/args" ]' \
    "refuses when preflight is $p (rc $rc)"
done
srv stub0 HOST=0.0.0.0 sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "not a loopback address" "$T/o" && [ ! -e "$T/stub0/args" ]' "HOST=0.0.0.0 is refused (rc $rc)"
srv stub0 HOST=192.168.1.5 ICUDA_ALLOW_NON_LOOPBACK=1 ICUDA_PREFLIGHT="$T/pf-abort" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && ! grep -q "not a loopback address" "$T/o" && grep -q "preflight did not" "$T/o"' \
  "ICUDA_ALLOW_NON_LOOPBACK=1 lets a non-loopback HOST past the host check (rc $rc)"
for a in --host --host=0.0.0.0 --port -m --model --connect; do
  srv stub0 sh "$S" start "$T/model.gguf" -- -v "$a" x > "$T/o" 2>&1; rc=$?
  check '[ "$rc" = 2 ] && grep -Eq "is set by serve.sh|opens a tunnel" "$T/o" && [ ! -e "$T/stub0/args" ]' "an extra $a is refused (rc $rc)"
done
sleep 600 & decoy=$!; mine+=("$decoy")
srv stub0 ICUDA_CLIENT_PGREP="^sleep 600$" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "another GPU client is running" "$T/o" && grep -q "$decoy" "$T/o" && [ ! -e "$T/stub0/args" ]' \
  "refuses while another GPU client runs (rc $rc)"

srv stub1 sh "$S" start "$T/model.gguf" -- -v > "$T/o1" 2>&1; rc=$?
p1=$(stubpid stub1)
check '[ "$rc" = 0 ] && grep -q "UP: http://127.0.0.1:$P1/v1" "$T/o1" && [ -n "$p1" ] && alive "$p1"' "starts and waits for /health (rc $rc)"
check 'grep -qx -- "-ngl" "$T/stub1/args" && grep -qx 99 "$T/stub1/args" && grep -qx 8192 "$T/stub1/args" && grep -qx 127.0.0.1 "$T/stub1/args" && grep -qx -- "-v" "$T/stub1/args"' \
  "passes -ngl 99, -c 8192, --host 127.0.0.1 and the extra args"
check 'grep -qx "TINYNV_SOCKET=$T/sock" "$T/stub1/env" && grep -q "^TINYGPU_APP=" "$T/stub1/env" && grep -q "^TINYNV_FW_DIR=" "$T/stub1/env" && ! grep -q "^ICUDA_NULL_DEVICE" "$T/stub1/env"' \
  "the server gets the socket, firmware dir and TinyGPU app, and no null device"
check 'grep -q "^pid=$p1$" "$T/logs/stub1/llama-server.pid" && ls "$T/logs/stub1"/llama-server-*.log >/dev/null 2>&1' "the pid file records the server and the log is next to it"
srv stub1b ICUDA_LOG_DIR="$T/logs/stub1" PORT="$P2" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "already running" "$T/o" && [ ! -e "$T/stub1b/args" ]' "refuses a second start while the recorded server is alive (rc $rc)"
srv stub2 ICUDA_LOG_DIR="$T/logs/stub2" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "already answers" "$T/o" && [ ! -e "$T/stub2/args" ]' "refuses a port that already answers (rc $rc)"
srv stub1 sh "$S" status > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "pid $p1" "$T/o" && grep -q "\"status\": \"ok\"" "$T/o" && grep -q "model.gguf" "$T/o"' "status: running (rc $rc)"
srv stub1 sh "$S" test > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "Paris." "$T/o" && grep -q "123.4 tokens/s" "$T/o" && grep -q "\"temperature\": 0" "$T/stub1/request" && grep -q "\"stream\": false" "$T/stub1/request"' \
  "test: one non-streaming chat completion, reply and tokens/s (rc $rc)"

srv stub3 ICUDA_LOG_DIR="$T/logs/stub3" PORT="$P2" sh "$S" start > "$T/o" 2>&1; rc=$?
p3=$(stubpid stub3)
check '[ "$rc" = 0 ] && alive "$p3"' "a second server on another port and log dir starts (rc $rc)"
srv stub1 sh "$S" stop > "$T/o" 2>&1; rc=$?
sleep 0.2
check '[ "$rc" = 0 ] && ! alive "$p1" && [ "$(grep -c TERM "$T/stub1/terms" 2>/dev/null)" = 1 ] && [ ! -e "$T/logs/stub1/llama-server.pid" ]' \
  "stop sends one SIGTERM to the recorded server and removes the pid file (rc $rc)"
check 'alive "$p3" && [ ! -e "$T/stub3/terms" ]' "stop signals only the recorded pid: the other server got nothing"
srv stub1 sh "$S" status > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ]' "status: not running (rc $rc)"
srv stub1 sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "not running" "$T/o"' "stop with nothing recorded does nothing (rc $rc)"
srv stub1 sh "$S" test > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ]' "test fails with no server (rc $rc)"
srv stub3 ICUDA_LOG_DIR="$T/logs/stub3" PORT="$P2" STUB_MODE=bad-chat sh "$S" test > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 0 ]' "test against the second server still works (its stub mode was fixed at its start) (rc $rc)"
srv stub3 ICUDA_LOG_DIR="$T/logs/stub3" PORT="$P2" sh "$S" stop > /dev/null 2>&1

srv stub4 STUB_MODE=bad-chat sh "$S" start > /dev/null 2>&1
srv stub4 sh "$S" test > "$T/o" 2>&1; rc=$?
check '[ "$rc" != 0 ] && grep -q "HTTP 500" "$T/o"' "test fails on a failed request (rc $rc)"
srv stub4 sh "$S" stop > /dev/null 2>&1

sh -c 'exit 0' & gone=$!; wait "$gone"
mkdir -p "$T/logs/stale"
printf 'pid=%s\nlstart=Mon Jan  1 00:00:00 2024\nbin=%s\nmodel=%s\nhost=127.0.0.1\nport=%s\nlog=%s\nstarted=0\nmode=card\n' \
  "$gone" "$T/bin/stub-server" "$T/model.gguf" "$P1" "$T/logs/stale/x.log" > "$T/logs/stale/llama-server.pid"
srv stale ICUDA_LOG_DIR="$T/logs/stale" sh "$S" status > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 2 ] && grep -q "stale" "$T/o" && [ -e "$T/logs/stale/llama-server.pid" ]' "status: a pid file for a dead pid is stale and kept (rc $rc)"
srv stale ICUDA_LOG_DIR="$T/logs/stale" sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 2 ] && grep -q "stale" "$T/o" && [ ! -e "$T/logs/stale/llama-server.pid" ]' "stop: a stale pid file is removed, nothing signalled (rc $rc)"
cp "$T/o" "$T/o.keep"
printf 'pid=%s\nlstart=x\nbin=%s\nmodel=m\nhost=127.0.0.1\nport=%s\nlog=x\nstarted=0\nmode=card\n' "$gone" "$T/bin/stub-server" "$P1" > "$T/logs/stale/llama-server.pid"
srv stale ICUDA_LOG_DIR="$T/logs/stale" sh "$S" start > "$T/o" 2>&1; rc=$?
ps5=$(stubpid stale)
check '[ "$rc" = 0 ] && grep -q "stale pid file" "$T/o" && alive "$ps5"' "start replaces a stale pid file (rc $rc)"
srv stale ICUDA_LOG_DIR="$T/logs/stale" sh "$S" stop > /dev/null 2>&1

mkdir -p "$T/logs/other"
ls_=$(LC_ALL=C TZ=UTC ps -p "$decoy" -o lstart= | sed 's/^ *//; s/ *$//')
printf 'pid=%s\nlstart=%s\nbin=%s\nmodel=m\nhost=127.0.0.1\nport=%s\nlog=x\nstarted=0\nmode=card\n' "$decoy" "$ls_" "$T/bin/stub-server" "$P1" > "$T/logs/other/llama-server.pid"
srv other ICUDA_LOG_DIR="$T/logs/other" sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 4 ] && grep -q "another program" "$T/o" && alive "$decoy" && [ -e "$T/logs/other/llama-server.pid" ]' "stop refuses a pid whose command is not the recorded server, and keeps the pid file (rc $rc)"
printf 'pid=%s\nlstart=Mon Jan  1 00:00:00 2024\nbin=%s\nmodel=m\nhost=127.0.0.1\nport=%s\nlog=x\nstarted=0\nmode=card\n' "$decoy" "sleep" "$P1" > "$T/logs/other/llama-server.pid"
srv other ICUDA_LOG_DIR="$T/logs/other" sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 4 ] && alive "$decoy" && [ -e "$T/logs/other/llama-server.pid" ]' "stop refuses a pid whose start time is not the recorded one, and keeps the pid file (rc $rc)"
for bad in 'pid=%s\nlstart=x\nbin=sleep\nhost=127.0.0.1\nport=1\n' 'pid=%s\nstarted=zz\n' 'garbage %s\n'; do
  printf "$bad" "$decoy" > "$T/logs/other/llama-server.pid"
  srv other ICUDA_LOG_DIR="$T/logs/other" sh "$S" status > "$T/o" 2>&1; rc=$?
  srv other ICUDA_LOG_DIR="$T/logs/other" sh "$S" stop > "$T/o2" 2>&1; rc2=$?
  check '[ "$rc" = 4 ] && [ "$rc2" = 4 ] && grep -q "malformed" "$T/o" && ! grep -qi "syntax error\|not running" "$T/o" "$T/o2" && alive "$decoy" && [ -e "$T/logs/other/llama-server.pid" ]' \
    "a malformed pid file ($(echo "$bad" | cut -c1-20)) is refused by status and stop, and kept (rc $rc, $rc2)"
done

srv tz TZ=Asia/Tokyo LC_ALL=C sh "$S" start > /dev/null 2>&1
ptz=$(stubpid tz)
srv tz TZ=UTC LC_ALL=fr_FR.UTF-8 sh "$S" status > "$T/o" 2>&1; rc=$?
srv tz TZ=America/Los_Angeles LC_ALL=de_DE.UTF-8 sh "$S" stop > "$T/o2" 2>&1; rc2=$?
check '[ "$rc" = 0 ] && [ "$rc2" = 0 ] && ! alive "$ptz"' "start and stop under different TZ and LC_ALL agree on the start time (rc $rc, $rc2)"

srv conn LLAMA_ARG_CONNECT=1 LLAMA_ARG_HOST=0.0.0.0 sh "$S" start > /dev/null 2>&1
check '! grep -q "^LLAMA_ARG_CONNECT=\|^LLAMA_ARG_HOST=" "$T/conn/env"' "LLAMA_ARG_CONNECT and LLAMA_ARG_HOST do not reach the server"
srv conn sh "$S" stop > /dev/null 2>&1

ls2=$(LC_ALL=C TZ=UTC ps -p "$decoy" -o lstart= | sed 's/^ *//; s/ *$//')
mkdir -p "$T/logs/lk/llama-server.pid.lock"; echo "$decoy" > "$T/logs/lk/llama-server.pid.lock/pid"; echo "$ls2" > "$T/logs/lk/llama-server.pid.lock/lstart"
srv lk ICUDA_LOG_DIR="$T/logs/lk" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "another start is running (pid $decoy" "$T/o" && [ ! -e "$T/lk/args" ] && [ -d "$T/logs/lk/llama-server.pid.lock" ]' "start refuses while another start holds the lock (rc $rc)"
echo "$gone" > "$T/logs/lk/llama-server.pid.lock/pid"
srv lk ICUDA_LOG_DIR="$T/logs/lk" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "left by a start that is gone" "$T/o" && [ ! -e "$T/lk/args" ] && [ -d "$T/logs/lk/llama-server.pid.lock" ]' "a lock left by a dead start is reported, not taken (rc $rc)"

srv ca ICUDA_LOG_DIR="$T/logs/cc" sh "$S" start > "$T/oa" 2>&1 & ja=$!
srv cb ICUDA_LOG_DIR="$T/logs/cc" sh "$S" start > "$T/ob" 2>&1 & jb=$!
wait "$ja"; ra=$?; wait "$jb"; rb=$?
nst=0; for d in ca cb; do [ -e "$T/$d/args" ] && nst=$((nst + 1)); done
win=ca; [ "$ra" = 0 ] || win=cb
check '[ "$nst" = 1 ] && { [ "$ra$rb" = 01 ] || [ "$ra$rb" = 10 ]; } && grep -Eq "only one start at a time|already running" "$T/oa" "$T/ob" && grep -q "^pid=$(stubpid $win)$" "$T/logs/cc/llama-server.pid" && [ ! -d "$T/logs/cc/llama-server.pid.lock" ]' \
  "two concurrent starts: one server, the pid file names it, the other start refused (rc $ra, $rb)"
srv cc ICUDA_LOG_DIR="$T/logs/cc" sh "$S" stop > /dev/null 2>&1

srv sw STUB_MODE=swap STUB_OTHER_PID="$decoy" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "exited during start" "$T/o" && grep -q "^pid=$decoy$" "$T/logs/sw/llama-server.pid"' "a start whose server died does not remove a pid file it did not write (rc $rc)"

srv stub6 STUB_MODE=slow START_TIMEOUT=2 sh "$S" start > "$T/o" 2>&1; rc=$?
p6=$(stubpid stub6)
check '[ "$rc" = 1 ] && grep -q "did not answer /health" "$T/o" && grep -q "stub llama-server listening" "$T/o" && alive "$p6" && [ -e "$T/logs/stub6/llama-server.pid" ]' \
  "start times out: prints the log tail, leaves the server and its pid file (rc $rc)"
srv stub6 sh "$S" status > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 3 ]' "status: running but not healthy (rc $rc)"
srv stub6 sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "has not finished loading" "$T/o" && grep -q "kill -TERM $p6" "$T/o" && alive "$p6" && [ ! -e "$T/stub6/terms" ]' \
  "stop does not signal a server that is not healthy, and prints the command (rc $rc)"
kill -KILL "$p6" 2>/dev/null

srv stub7 STUB_MODE=busy sh "$S" start > /dev/null 2>&1
p7=$(stubpid stub7)
srv stub7 sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "is processing a request" "$T/o" && alive "$p7" && [ ! -e "$T/stub7/terms" ]' "stop does not signal a server in the middle of a request (rc $rc)"
kill -KILL "$p7" 2>/dev/null

srv stub11 STUB_MODE=no-slots sh "$S" start > /dev/null 2>&1
p11=$(stubpid stub11)
srv stub11 sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "did not say whether a request is running" "$T/o" && alive "$p11" && [ ! -e "$T/stub11/terms" ]' "stop does not signal when /slots does not answer (rc $rc)"
kill -KILL "$p11" 2>/dev/null

srv stub8 STUB_MODE=ignore-term STOP_TIMEOUT=2 sh "$S" start > /dev/null 2>&1
p8=$(stubpid stub8)
srv stub8 STOP_TIMEOUT=2 sh "$S" stop > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "still running" "$T/o" && alive "$p8" && [ "$(grep -c TERM "$T/stub8/terms")" = 1 ] && [ -e "$T/logs/stub8/llama-server.pid" ]' \
  "a server that outlives SIGTERM gets nothing more: one TERM, no KILL, pid file kept (rc $rc)"
kill -KILL "$p8" 2>/dev/null

srv stub9 STUB_MODE=die sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 1 ] && grep -q "exited during start" "$T/o" && [ ! -e "$T/logs/stub9/llama-server.pid" ]' "a server that dies at start is reported and its pid file removed (rc $rc)"

srv stub10 TINYNV_SOCKET="$T/no-sock" TINYNV_PCI=x ICUDA_NULL_DEVICE=1 ICUDA_CLIENT_PGREP="^sleep 600$" sh "$S" start > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 0 ] && grep -q "null device" "$T/o" && grep -qx "ICUDA_NULL_DEVICE=1" "$T/stub10/env" && ! grep -q "^TINYNV_SOCKET=" "$T/stub10/env" && ! grep -q "^TINYNV_PCI=" "$T/stub10/env"' \
  "ICUDA_NULL_DEVICE=1: no socket needed, and the server gets no TINYNV_SOCKET or TINYNV_PCI (rc $rc)"
srv stub10 sh "$S" status > "$T/o" 2>&1
check 'grep -q "null device" "$T/o"' "status says the server is on the null device"
srv stub10 sh "$S" stop > /dev/null 2>&1

srv stub0 sh "$S" restart > "$T/o" 2>&1; rc=$?
check '[ "$rc" = 2 ] && grep -q "usage" "$T/o"' "an unknown subcommand prints usage (rc $rc)"

echo "serve-test: $n checks run, $f failed"
[ "$f" = 0 ]
