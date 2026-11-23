#!/bin/bash
# Supervisor exit/clear ordering tests. Every process and file belongs to this test; no socket is contacted.
set -u
B=$(cd "${1:?build directory}" && pwd)
SELECT=${2:-all}
D=$(mktemp -d /tmp/icuda-sup-extra.XXXXXX)
checks=0 fails=0
check() { checks=$((checks+1)); if ! eval "$1"; then fails=$((fails+1)); echo "FAIL: $2"; fi; }
cat > "$D/child" <<'CHILD'
#!/bin/sh
case "$Q4_CHILD_MODE" in
  exit1) exit 1 ;;
  exit3) exit 3 ;;
  ignore) exec perl -e '$SIG{TERM}="IGNORE"; open(my $f, ">", $ARGV[0]) or die $!; print $f "$$\n"; close($f); sleep 60' "$Q4_CHILD_PIDFILE" ;;
esac
exit 2
CHILD
cat > "$D/clear" <<'CLEAR'
#!/bin/sh
case "$Q4_CLEAR_MODE" in
  signal) kill -TERM $$; exit 90 ;;
  hang) echo $$ > "$Q4_HELPER_PIDFILE"; exec sleep 60 ;;
  order)
    p=$(cat "$Q4_CHILD_PIDFILE")
    if kill -0 "$p" 2>/dev/null; then echo live > "$Q4_MARKER"; else echo reaped > "$Q4_MARKER"; fi ;;
  *) echo clear > "$Q4_MARKER" ;;
esac
exit 0
CLEAR
chmod +x "$D/child" "$D/clear"
export Q4_CHILD_PIDFILE="$D/child.pid" Q4_HELPER_PIDFILE="$D/helper.pid" Q4_MARKER="$D/marker"
wait_for_file() { local n=0; while [ ! -s "$1" ] && [ "$n" -lt 100 ]; do sleep 0.02; n=$((n+1)); done; [ -s "$1" ]; }
wait_log() { local n=0; while ! grep -q "$2" "$1" 2>/dev/null && [ "$n" -lt 250 ]; do sleep 0.02; n=$((n+1)); done; grep -q "$2" "$1" 2>/dev/null; }
kill_if_matches() { local p=$1 pattern=$2; case "$(ps -ww -o command= -p "$p" 2>/dev/null)" in *"$pattern"*) kill -KILL "$p" 2>/dev/null ;; esac; }
wait_exit() { local n=0; while kill -0 "$1" 2>/dev/null && [ "$n" -lt "$2" ]; do sleep 0.05; n=$((n+1)); done; if kill -0 "$1" 2>/dev/null; then ST=124; else wait "$1"; ST=$?; fi; }
run_sup() { "${Q4_SUP_BIN:-$B/icuda-supervise}" --bmclear "$D/clear" --sock "$D/no-socket" --no-clear-first --grace-s 1 --clear-deadline-ms 100 -- "$D/child" 2>"$D/$1.log" & SPID=$!; }
if [ "$SELECT" = all ] || [ "$SELECT" = exits ]; then
  for code in 1 3; do
    rm -f "$D/marker"
    export Q4_CHILD_MODE="exit$code" Q4_CLEAR_MODE=normal
    run_sup "exit$code"; wait_exit "$SPID" 100
    check '[ "$ST" = 1 ] && [ "$(cat "$D/marker" 2>/dev/null)" = clear ]' "exit $code must run and verify the clear (supervisor $ST)"
    if [ "$ST" = 124 ]; then kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null; fi
  done
fi
if [ "$SELECT" = all ] || [ "$SELECT" = real_exits ]; then
  echo "real icudad exit 1: verified teardown, then forced reconnect failure"
  rm -f "$D/marker"
  "$B/mock_tg" --listen "$D/reconnect.sock" 2>"$D/reconnect.mock.log" & MPID=$!
  for _ in $(seq 1 200); do [ -S "$D/reconnect.sock" ] && break; sleep 0.01; done
  export Q4_CLEAR_MODE=normal ICUDAD_RECYCLE_DEFER_MAX=1 ICUDAD_RECONNECT_MS=250
  "$B/icuda-supervise" --bmclear "$D/clear" --sock "$D/reconnect.sock" --no-clear-first -- "$B/icudad-reconnect-fail" --listen "$D/reconnect.i.sock" 2>"$D/reconnect.log" & SPID=$!
  for _ in $(seq 1 200); do [ -S "$D/reconnect.i.sock" ] && break; sleep 0.01; done
  TINYNV_SOCKET="$D/reconnect.i.sock" "$B/card_fakeclient" dma >"$D/reconnect.client" 2>&1 & CPID=$!
  wait_log "$D/reconnect.client" "card_fakeclient: running"
  kill_if_matches "$CPID" "$B/card_fakeclient"; wait "$CPID" 2>/dev/null
  wait_exit "$SPID" 180
  check '[ "$ST" = 1 ] && grep -q "could not connect again" "$D/reconnect.log" && grep -q "exited 1" "$D/reconnect.log" && [ "$(cat "$D/marker" 2>/dev/null)" = clear ]' "real reconnect failure exits 1 and runs the clear (supervisor $ST)"
  if [ "$ST" = 124 ]; then p=$(sed -n 's/.*icudad started, pid \([0-9]*\).*/\1/p' "$D/reconnect.log" | head -1); [ -n "$p" ] && kill_if_matches "$p" "$D/reconnect.i.sock"; kill_if_matches "$SPID" "$D/reconnect.sock"; wait "$SPID" 2>/dev/null; fi
  kill "$MPID" 2>/dev/null; wait "$MPID" 2>/dev/null

  echo "real icudad exit 3: stop while its startup confirm is queued"
  rm -f "$D/marker" "$D/holder.ready"
  "$B/mock_tg" --listen "$D/unserved.sock" 2>"$D/unserved.mock.log" & MPID=$!
  for _ in $(seq 1 200); do [ -S "$D/unserved.sock" ] && break; sleep 0.01; done
  perl -MIO::Socket::UNIX -e 'my $s=IO::Socket::UNIX->new(Peer=>$ARGV[0]) or die $!; open(my $f, ">", $ARGV[1]) or die $!; print $f "ready\n"; close $f; sleep 60' "$D/unserved.sock" "$D/holder.ready" & HPID=$!
  wait_for_file "$D/holder.ready"
  ICUDAD_CONFIRM_MS=250 ICUDAD_RETRY_MS=200 ICUDAD_RETRY_MAX_MS=400 "$B/icuda-supervise" --bmclear "$D/clear" --sock "$D/unserved.sock" --no-clear-first -- "$B/icudad" --confirm-start --listen "$D/unserved.i.sock" 2>"$D/unserved.log" & SPID=$!
  wait_log "$D/unserved.log" "upstream session 1 not confirmed"
  kill -TERM "$SPID" 2>/dev/null
  wait_exit "$SPID" 180
  check '[ "$ST" = 1 ] && grep -q "was never served.*exiting 3" "$D/unserved.log" && [ "$(cat "$D/marker" 2>/dev/null)" = clear ]' "real unserved stop exits 3 and runs the clear (supervisor $ST)"
  if [ "$ST" = 124 ]; then p=$(sed -n 's/.*icudad started, pid \([0-9]*\).*/\1/p' "$D/unserved.log" | head -1); [ -n "$p" ] && kill_if_matches "$p" "$D/unserved.i.sock"; kill_if_matches "$SPID" "$D/unserved.sock"; wait "$SPID" 2>/dev/null; fi
  kill -KILL "$HPID" 2>/dev/null; wait "$HPID" 2>/dev/null
  kill "$MPID" 2>/dev/null; wait "$MPID" 2>/dev/null
  unset ICUDAD_RECYCLE_DEFER_MAX ICUDAD_RECONNECT_MS
fi
if [ "$SELECT" = all ] || [ "$SELECT" = signal ]; then
  export Q4_CHILD_MODE=exit1 Q4_CLEAR_MODE=signal
  run_sup signal; wait_exit "$SPID" 100
  check '[ "$ST" = 3 ] && grep -q "NOT confirmed off" "$D/signal.log"' "a signalled clear cannot verify bus master off (supervisor $ST)"
  if [ "$ST" = 124 ]; then kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null; fi
fi
if [ "$SELECT" = all ] || [ "$SELECT" = order ]; then
  rm -f "$D/marker" "$D/child.pid"
  export Q4_CHILD_MODE=ignore Q4_CLEAR_MODE=order
  Q4_SUP_BIN="$B/icuda-supervise-status-seed" run_sup order
  wait_for_file "$D/child.pid"
  kill -TERM "$SPID"
  wait_exit "$SPID" 120
  check '[ "$ST" = 1 ] && [ "$(cat "$D/marker" 2>/dev/null)" = reaped ]' "clear starts only after the killed child is reaped (supervisor $ST)"
  if [ "$ST" = 124 ]; then
    p=$(cat "$D/child.pid" 2>/dev/null); [ -n "$p" ] && kill_if_matches "$p" "$D/child.pid"
    kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
  fi
fi
if [ "$SELECT" = all ] || [ "$SELECT" = bound ]; then
  rm -f "$D/helper.pid"
  export Q4_CHILD_MODE=exit1 Q4_CLEAR_MODE=hang
  run_sup bound; wait_exit "$SPID" 380
  check '[ "$ST" = 3 ] && grep -q "past its own hard bound: SIGKILL" "$D/bound.log"' "a hung helper is killed at its hard bound and not verified (supervisor $ST)"
  if [ "$ST" = 124 ]; then
    p=$(cat "$D/helper.pid" 2>/dev/null); [ -n "$p" ] && kill -KILL "$p" 2>/dev/null
    kill -KILL "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
  fi
  # A mutant can exit while its own helper still sleeps; identify this test's helper before cleaning it up.
  p=$(cat "$D/helper.pid" 2>/dev/null)
  if [ -n "$p" ]; then case "$(ps -ww -o command= -p "$p" 2>/dev/null)" in *"sleep 60"*) kill -KILL "$p" 2>/dev/null ;; esac; fi
fi
printf 'supervise-extra-test: %d checks run, %d failed (logs in %s)\n' "$checks" "$fails" "$D"
[ "$checks" -gt 0 ] && [ "$fails" = 0 ]
