#!/bin/sh
# New file. Its start/stop shape follows macuda tools/serve.sh @ 4dfe821; no code was copied.
set -u

ICUDA="${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd)}"
BIN="${LLAMA_SERVER:-$ICUDA/build/cuda/sm_86/bin/llama-server}"
MODEL="${MODEL:-$ICUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf}"
SOCKET="${TINYNV_SOCKET:-$HOME/Library/Application Support/icuda/icudad.sock}"
FWDIR="${TINYNV_FW_DIR:-$ICUDA/build/firmware}"
APP="${TINYGPU_APP:-/Applications/TinyGPU.app/Contents/MacOS/TinyGPU}"
PREFLIGHT="${ICUDA_PREFLIGHT:-$ICUDA/tools/preflight.sh}"
LOGDIR="${ICUDA_LOG_DIR:-$HOME/Library/Logs/icuda}"
PIDF="$LOGDIR/llama-server.pid"
HOST="${HOST:-127.0.0.1}"
PORT="${PORT:-8080}"
CTX="${CTX:-8192}"
PARALLEL="${PARALLEL:-1}"
START_TIMEOUT="${START_TIMEOUT:-300}"
STOP_TIMEOUT="${STOP_TIMEOUT:-60}"
CLIENTS="${ICUDA_CLIENT_PGREP:-(^|/)(llama-[a-z-]+|test-backend-ops|sd-cli[a-z-]*|hello_cuda|sm_map|(test|train)_gpt2[a-z0-9]*|tinynv-[a-z-]+|robench|tgbench)( |$)|nv_shim_step|tools/(serve|disagg-[a-z]+)\.sh|nvmini\.py|nv_e[0-9]_[a-z]+\.py|nv_quiesce}"
NULLDEV=0; [ "${ICUDA_NULL_DEVICE:-}" = 1 ] && NULLDEV=1

usage() {
  echo "usage: $0 start [model.gguf] [-- extra llama-server args] | stop | status | test [prompt]" >&2
  exit 2
}

field() { sed -n "s/^$1=//p" "$PIDF" | head -n 1; }

url_of() { case "$1" in *:*) echo "http://[$1]:$2" ;; *) echo "http://$1:$2" ;; esac; }

health_code() { curl -s -m 3 -o /dev/null -w '%{http_code}' "$1/health" 2>/dev/null; }

lstart_of() { LC_ALL=C TZ=UTC ps -p "$1" -o lstart= 2>/dev/null | sed 's/^ *//; s/ *$//'; }

identity() {
  [ -f "$PIDF" ] || { echo none; return; }
  pid=$(field pid); want_ls=$(field lstart); want_bin=$(field bin)
  for v in "$pid" "$(field port)" "$(field started)"; do
    case "$v" in ''|*[!0-9]*) echo "unknown: $PIDF is malformed"; return ;; esac
  done
  [ -n "$want_ls" ] && [ -n "$want_bin" ] && [ -n "$(field host)" ] || { echo "unknown: $PIDF is malformed"; return; }
  if ! kill -0 "$pid" 2>/dev/null; then echo "stale: pid $pid is not running"; return; fi
  got_ls=$(lstart_of "$pid")
  got_cmd=$(ps -p "$pid" -o command= 2>/dev/null)
  case "$got_cmd" in
    "$want_bin "*|*" $want_bin "*) ;;
    *) echo "unknown: pid $pid is running another program ($(echo "$got_cmd" | cut -c1-80))"; return ;;
  esac
  [ "$got_ls" = "$want_ls" ] || { echo "unknown: pid $pid started at $got_ls UTC, not at the recorded $want_ls"; return; }
  echo ours
}

refuse_unknown() {
  echo "${1#unknown: }: not acting on it. Check it by hand (ps -p $(field pid)); remove $PIDF only once you know no server of ours runs" >&2
  exit 4
}

LOCKD="$PIDF.lock"
take_lock() {
  mkdir -p "$LOGDIR" || exit 1
  if ! mkdir "$LOCKD" 2>/dev/null; then
    h=$(cat "$LOCKD/pid" 2>/dev/null); hl=$(cat "$LOCKD/lstart" 2>/dev/null)
    case "$h" in ''|*[!0-9]*) echo "another start holds $LOCKD (its pid is not recorded yet); only one start at a time. If no start is running, remove that directory" >&2; exit 1 ;; esac
    if kill -0 "$h" 2>/dev/null && [ "$(lstart_of "$h")" = "$hl" ]; then
      echo "another start is running (pid $h holds $LOCKD); only one start at a time" >&2; exit 1
    fi
    echo "$LOCKD is left by a start that is gone (pid $h); remove that directory, then start again" >&2; exit 1
  fi
  trap 'rm -rf "$LOCKD"' EXIT
  trap 'exit 1' INT TERM HUP
  echo $$ > "$LOCKD/pid.tmp"; lstart_of $$ > "$LOCKD/lstart"; mv "$LOCKD/pid.tmp" "$LOCKD/pid"
}

tail_log() { [ -n "$1" ] && [ -f "$1" ] && tail -n "$2" "$1" | cut -c1-200 | sed 's/^/   /'; }

do_start() {
  if [ $# -gt 0 ] && [ "$1" != -- ]; then MODEL=$1; shift; fi
  if [ $# -gt 0 ]; then [ "$1" = -- ] || usage; shift; fi
  for a in "$@"; do
    case "$a" in
      --host|--host=*|--port|--port=*|-m|--model|--model=*)
        echo "$a is set by serve.sh (HOST, PORT, the model argument); do not pass it after --" >&2; exit 2 ;;
      --connect|--connect=*)
        echo "$a opens a tunnel to other machines; serve.sh does not pass it" >&2; exit 2 ;;
    esac
  done
  case "$HOST" in
    127.0.0.1|localhost|::1) ;;
    *) if [ "${ICUDA_ALLOW_NON_LOOPBACK:-}" != 1 ]; then
         echo "HOST=$HOST is not a loopback address: llama-server has no authentication by default" >&2
         echo "set ICUDA_ALLOW_NON_LOOPBACK=1 as well if you really mean to serve other machines" >&2
         exit 1
       fi
       echo "ICUDA_ALLOW_NON_LOOPBACK=1: serving on $HOST" ;;
  esac
  if [ ! -x "$BIN" ]; then
    echo "llama-server not found at $BIN" >&2
    echo "build it first: see examples/llama-server/README.md, Prerequisites (or set LLAMA_SERVER)" >&2
    exit 1
  fi
  [ -f "$MODEL" ] || { echo "model not found at $MODEL" >&2; exit 1; }
  take_lock
  id=$(identity)
  case "$id" in
    unknown*) refuse_unknown "$id" ;;
    ours) echo "already running (pid $(field pid), $(url_of "$(field host)" "$(field port)")); stop it first" >&2; exit 1 ;;
    stale*) echo "removing a stale pid file ($PIDF: ${id#stale: })"; rm -f "$PIDF" ;;
  esac
  if [ "$NULLDEV" = 1 ]; then
    echo "ICUDA_NULL_DEVICE=1: null device, no service socket is passed; launches are not executed, replies are meaningless"
  else
    if [ ! -S "$SOCKET" ]; then
      echo "icudad socket not found at $SOCKET" >&2
      echo "is icudad running? check: pgrep -fl icudad" >&2
      exit 1
    fi
    others=$(pgrep -fl "$CLIENTS" 2>/dev/null)
    if [ -n "$others" ]; then
      echo "another GPU client is running; iCuda runs one program at a time:" >&2
      echo "$others" | cut -c1-120 | sed 's/^/   /' >&2
      exit 1
    fi
  fi
  url=$(url_of "$HOST" "$PORT")
  code=$(health_code "$url")
  if [ -n "$code" ] && [ "$code" != 000 ]; then
    echo "$url already answers (HTTP $code): another server holds port $PORT; set PORT" >&2
    exit 1
  fi
  pf=$(sh "$PREFLIGHT" 2>&1); pfrc=$?
  if [ "$pfrc" != 0 ] || ! printf '%s\n' "$pf" | tail -n 1 | grep -q '^VERDICT: OK'; then
    printf '%s\n' "$pf" | tail -n 15 | sed 's/^/   /' >&2
    echo "preflight did not end in VERDICT: OK (rc $pfrc): not touching the GPU" >&2
    exit 1
  fi

  noexp=""; [ "${ICUDA_ALLOW_NON_LOOPBACK:-}" = 1 ] || noexp="-u LLAMA_ARG_CONNECT -u LLAMA_ARG_HOST"
  log="$LOGDIR/llama-server-$(date +%Y%m%d-%H%M%S).log"
  if [ "$NULLDEV" = 1 ]; then
    nohup nice -n 19 env $noexp -u TINYNV_SOCKET -u TINYNV_PCI ICUDA_NULL_DEVICE=1 TINYNV_FW_DIR="$FWDIR" TINYGPU_APP="$APP" \
      "$BIN" -m "$MODEL" -ngl 99 -c "$CTX" --parallel "$PARALLEL" --host "$HOST" --port "$PORT" "$@" \
      < /dev/null > "$log" 2>&1 &
  else
    nohup nice -n 19 env $noexp TINYNV_SOCKET="$SOCKET" TINYNV_FW_DIR="$FWDIR" TINYGPU_APP="$APP" \
      "$BIN" -m "$MODEL" -ngl 99 -c "$CTX" --parallel "$PARALLEL" --host "$HOST" --port "$PORT" "$@" \
      < /dev/null > "$log" 2>&1 &
  fi
  pid=$!
  t0=$(date +%s)
  ls_=$(lstart_of "$pid")
  mode=card; [ "$NULLDEV" = 1 ] && mode=null
  printf 'pid=%s\nlstart=%s\nbin=%s\nmodel=%s\nhost=%s\nport=%s\nlog=%s\nstarted=%s\nmode=%s\n' \
    "$pid" "$ls_" "$BIN" "$MODEL" "$HOST" "$PORT" "$log" "$t0" "$mode" > "$PIDF.tmp" && mv "$PIDF.tmp" "$PIDF"
  echo "== llama-server pid $pid  $url  model $(basename "$MODEL")  log $log"
  while :; do
    if ! kill -0 "$pid" 2>/dev/null; then
      echo "llama-server exited during start; tail of $log:" >&2
      tail_log "$log" 20 >&2
      [ "$(field pid)" = "$pid" ] && rm -f "$PIDF"
      exit 1
    fi
    [ "$(health_code "$url")" = 200 ] && break
    if [ $(( $(date +%s) - t0 )) -ge "$START_TIMEOUT" ]; then
      echo "llama-server did not answer /health with 200 within $START_TIMEOUT s; tail of $log:" >&2
      tail_log "$log" 20 >&2
      echo "it is left running (pid $pid, pid file kept): $0 status to watch it, $0 stop once it is healthy" >&2
      exit 1
    fi
    sleep 1
  done
  echo "   UP: $url/v1  ($(( $(date +%s) - t0 )) s to healthy)  next: $0 test"
}

do_stop() {
  id=$(identity)
  case "$id" in
    none) echo "not running (no pid file at $PIDF)"; return 0 ;;
    unknown*) refuse_unknown "$id" ;;
    stale*) echo "${id#stale: }: stale pid file, nothing signalled; removed $PIDF"; rm -f "$PIDF"; exit 2 ;;
  esac
  pid=$(field pid); url=$(url_of "$(field host)" "$(field port)")
  code=$(health_code "$url")
  if [ "$code" != 200 ]; then
    echo "llama-server (pid $pid) has not finished loading or does not answer ($url/health: HTTP ${code:-none}); nothing signalled." >&2
    echo "Its own SIGTERM handler is installed only once the model is loaded. SIGTERM before that is not tested on the card." >&2
    echo "Wait and retry $0 stop, or stop it yourself: kill -TERM $pid; then run sh $ICUDA/tools/preflight.sh" >&2
    exit 1
  fi
  slots=$(curl -s -m 3 "$url/slots" 2>/dev/null)
  if printf '%s' "$slots" | grep -Eq '"is_processing": ?true'; then
    echo "llama-server (pid $pid) is processing a request; nothing signalled. SIGTERM mid-request is not tested on the card." >&2
    echo "Wait for it to finish and retry, or stop it yourself: kill -TERM $pid" >&2
    exit 1
  fi
  if ! printf '%s' "$slots" | grep -Eq '"is_processing": ?false'; then
    echo "llama-server (pid $pid): $url/slots did not say whether a request is running; nothing signalled." >&2
    echo "Stop it yourself when it is idle: kill -TERM $pid" >&2
    exit 1
  fi
  kill -TERM "$pid" || exit 1
  t0=$(date +%s)
  while kill -0 "$pid" 2>/dev/null; do
    if [ $(( $(date +%s) - t0 )) -ge "$STOP_TIMEOUT" ]; then
      echo "llama-server (pid $pid) is still running $STOP_TIMEOUT s after one SIGTERM; nothing more was sent. Tail of its log:" >&2
      tail_log "$(field log)" 10 >&2
      echo "A second SIGTERM makes llama-server call exit(1) from its signal handler; that is not tested on the card." >&2
      echo "kill -KILL was tested on the card for a client mid-decode (README.md, Is it safe), not for llama-server." >&2
      echo "Your choice: wait, or kill -KILL $pid; then run sh $ICUDA/tools/preflight.sh before the next GPU program." >&2
      exit 1
    fi
    sleep 0.5
  done
  rm -f "$PIDF"
  echo "stopped llama-server pid $pid ($(( $(date +%s) - t0 )) s after SIGTERM)"
}

do_status() {
  id=$(identity)
  case "$id" in
    none) echo "not running (no pid file at $PIDF)"; exit 1 ;;
    unknown*) refuse_unknown "$id" ;;
    stale*) echo "${id#stale: }: stale pid file $PIDF ($0 start or stop removes it)"; exit 2 ;;
  esac
  pid=$(field pid); url=$(url_of "$(field host)" "$(field port)")
  up=$(( $(date +%s) - $(field started) ))
  h=$(curl -s -m 3 "$url/health" 2>/dev/null); code=$(health_code "$url")
  echo "running: pid $pid, up $((up / 3600))h$(( (up % 3600) / 60 ))m$((up % 60))s, $url/v1"
  echo "model:   $(field model)"
  [ "$(field mode)" = null ] && echo "device:  null device (ICUDA_NULL_DEVICE=1): replies are meaningless"
  echo "health:  HTTP ${code:-none} ${h:-}"
  echo "log:     $(field log)"
  tail_log "$(field log)" 5
  [ "$code" = 200 ] || exit 3
}

do_test() {
  [ -f "$PIDF" ] || { echo "not running (no pid file at $PIDF)" >&2; exit 1; }
  url=$(url_of "$(field host)" "$(field port)")
  prompt=${1:-"What is the capital of France? Answer in one word."}
  body=$(/usr/bin/python3 -I -c 'import json,sys; print(json.dumps({"messages": [{"role": "user", "content": sys.argv[1]}], "temperature": 0, "max_tokens": int(sys.argv[2]), "stream": False}))' "$prompt" "${MAX_TOKENS:-32}") || exit 1
  out=$(mktemp "${TMPDIR:-/tmp}/serve-test.XXXXXX") || exit 1
  code=$(curl -s -m "${TEST_TIMEOUT:-300}" -o "$out" -w '%{http_code}' -H 'Content-Type: application/json' --data "$body" "$url/v1/chat/completions")
  if [ "$code" != 200 ]; then
    echo "$url/v1/chat/completions answered HTTP ${code:-none}: $(head -c 300 "$out")" >&2
    rm -f "$out"; exit 1
  fi
  /usr/bin/python3 -I -c '
import json, sys
d = json.load(open(sys.argv[1]))
text = d["choices"][0]["message"]["content"]
t = d.get("timings", {})
print(text.strip())
if "predicted_per_second" in t:
    print("--- %s tokens at %.1f tokens/s" % (t.get("predicted_n"), t["predicted_per_second"]))
else:
    print("--- no timings in the response")
' "$out"; rc=$?
  rm -f "$out"
  exit $rc
}

cmd=${1:-}; [ $# -gt 0 ] && shift
case "$cmd" in
  start) do_start "$@" ;;
  stop) do_stop ;;
  status) do_status ;;
  test) do_test "$@" ;;
  *) usage ;;
esac
