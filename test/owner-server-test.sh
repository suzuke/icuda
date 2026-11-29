#!/bin/bash

set -u
B=$(cd "${1:?build directory}" && pwd)
D=$(cd "$(mktemp -d /tmp/icuda-owner-server.XXXXXX)" && pwd -P)
SELECT=${2:-all}
SUP=${ICUDA_OWNER_TEST_BIN:-$B/icuda-supervise-owner-test}
want() { [ "$SELECT" = all ] || [ "$SELECT" = "$1" ]; }
checks=0 fails=0
PIDS=()
check() { checks=$((checks + 1)); if ! eval "$1"; then fails=$((fails + 1)); echo "FAIL: $2"; fi; }
cleanup() {


  for p in "${PIDS[@]}"; do case "$(ps -ww -o command= -p "$p" 2>/dev/null)" in *"--snapshot-dir $D/"*) kill -STOP "$p" 2>/dev/null ;; esac; done
  for f in "$D"/*.log; do [ -f "$f" ] || continue; while read -r p; do PIDS+=("$p"); done < <(sed -n -E 's/.*(owned server|icudad) started, pid ([0-9]+).*/\2/p' "$f"); done
  for p in "${PIDS[@]}"; do case "$(ps -ww -o command= -p "$p" 2>/dev/null)" in *"$D"*) kill -KILL "$p" 2>/dev/null ;; esac; done
  for f in "$D"/*.held-pids; do [ -f "$f" ] || continue; while read -r p; do
    if [ "$(ps -o comm= -p "$p" 2>/dev/null | tr -d ' ')" = sleep ] && lsof -n -p "$p" 2>/dev/null | grep -Fq "$D/"; then kill -KILL "$p" 2>/dev/null || :; fi
  done < "$f"; done
  for p in "${PIDS[@]}"; do wait "$p" 2>/dev/null || :; done
}
trap cleanup EXIT
wait_log() { local i; for ((i=0;i<400;i++)); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep .02; done; return 1; }
wait_exit() { local i; for ((i=0;i<${2:-800};i++)); do kill -0 "$1" 2>/dev/null || { wait "$1"; ST=$?; return; }; sleep .02; done; ST=124; }
server_pid() { sed -n 's/.*owned server started, pid \([0-9]*\).*/\1/p' "$1" | tail -1; }
stop_private_server() {
  local p=$1 path=$2 i cmd
  cmd=$(ps -ww -o command= -p "$p" 2>/dev/null)
  case "$cmd" in *"$path"*) kill -KILL "$p" 2>/dev/null ;; esac
  for ((i=0;i<200;i++)); do
    cmd=$(ps -ww -o command= -p "$p" 2>/dev/null)
    case "$cmd" in *"$path"*) sleep .01 ;; *) return ;; esac
  done
}
start_sup() {
  local name=$1; shift
  mkdir -p "$D/$name"
  env ICUDA_OWNER_TEST_LOCK="$D/$name.lock" ICUDA_OWNER_TEST_IOREG="$D/ioreg" "$@" \
    "$SUP" --server "$B/FakeTinyGPU" --snapshot-dir "$D/$name" --server-wait-ms 800 \
    --bmclear "${OWNER_CLEAR:-$B/icuda-bmclear}" --sock "$D/$name/server.sock" --grace-s 2 --clear-deadline-ms 1200 -- \
    "$B/icudad" --confirm-start --listen "$D/$name/icudad.sock" 2>"$D/$name.log" & SPID=$!; PIDS+=("$SPID")
}
cat > "$D/ioreg" <<'IOREG'
#!/bin/sh
printf 'unrelated-private-property\n'
printf '"pci-dart-error-data" = <0001>\n'
IOREG
chmod +x "$D/ioreg"

printf 'owner-server-test: working in %s\n' "$D"

if want refusal; then
mkdir -p "$D/refusal"
env ICUDA_OWNER_TEST_LOCK="$D/refusal.lock" "$SUP" --server "$B/FakeTinyGPU" --snapshot-dir "$D/refusal" --no-clear-first \
 --bmclear "$B/icuda-bmclear" --sock "$D/refusal/server.sock" -- "$B/icudad" --confirm-start --listen "$D/refusal/i.sock" 2>"$D/refusal-first.log"; A=$?
env ICUDA_OWNER_TEST_LOCK="$D/refusal.lock" "$SUP" --server "$B/FakeTinyGPU" --snapshot-dir "$D/refusal" \
 --bmclear "$B/icuda-bmclear" --sock "$D/refusal/server.sock" -- "$B/icudad" --listen "$D/refusal/i.sock" 2>"$D/refusal-confirm.log"; BRC=$?
check '[ "$A" = 2 ] && [ "$BRC" = 2 ] && ! [ -e "$D/refusal/server.sock" ]' 'server ownership refuses disabled clear-first or missing confirm-start before spawning'
fi

if want process; then

"$B/FakeTinyGPU" server "$D/foreign.sock" >"$D/foreign.out" 2>&1 & F=$!; PIDS+=("$F")
for ((i=0;i<400;i++)); do [ -S "$D/foreign.sock" ] && break; sleep .01; done
start_sup process
wait_exit "$SPID"
check '[ "$ST" = 3 ] && grep -q "server process already exists" "$D/process.log" && kill -0 "$F" 2>/dev/null' 'card-wide process guard refuses and leaves foreign server alive'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

mkdir -p "$D/busy"
"$B/FakeTinyGPU" server "$D/busy/server.sock" >"$D/busy-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
for ((i=0;i<400;i++)); do [ -S "$D/busy/server.sock" ] && break; sleep .01; done
perl -MIO::Socket::UNIX -e 'my $a=IO::Socket::UNIX->new(Peer=>$ARGV[0]) or die $!; select undef,undef,undef,.1; my $b=IO::Socket::UNIX->new(Peer=>$ARGV[0]) or die $!; $|=1; print "ready\n"; sleep 30' "$D/busy/server.sock" >"$D/busy-holder.log" 2>&1 & H=$!; PIDS+=("$H")
wait_log "$D/busy-holder.log" ready
python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.settimeout(.3)
try: s.connect(sys.argv[1])
except OSError: sys.exit(0)
sys.exit(1)' "$D/busy/server.sock"; BUSY=$?
start_sup busy
wait_exit "$SPID"
check '[ "$BUSY" = 0 ] && [ "$ST" = 3 ] && grep -q "server process already exists" "$D/busy.log" && ! grep -q "owned server started" "$D/busy.log" && kill -0 "$F" 2>/dev/null' 'a busy server is never replaced when its backlog refuses connections'
kill -TERM "$H" "$F" 2>/dev/null; wait "$H" 2>/dev/null || :; wait "$F" 2>/dev/null || :

fi

if want accept; then

mkdir -p "$D/accept"
python3 -u -c 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(4); print("ready",flush=True); time.sleep(30)' "$D/accept/server.sock" >"$D/accept.foreign" 2>&1 & F=$!; PIDS+=("$F")
wait_log "$D/accept.foreign" ready
start_sup accept
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "socket path exists" "$D/accept.log" && kill -0 "$F" 2>/dev/null' 'accepting-socket guard refuses and leaves listener alive'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

fi

if want backlog; then
mkdir -p "$D/backlog"
python3 -u -c 'import socket,sys,time
s=socket.socket(socket.AF_UNIX);s.bind(sys.argv[1]);s.listen(1)
a=socket.socket(socket.AF_UNIX);a.connect(sys.argv[1])
b=socket.socket(socket.AF_UNIX)
try: b.connect(sys.argv[1]); print("not-full",flush=True); sys.exit(1)
except ConnectionRefusedError: print("ready",flush=True)
time.sleep(30)' "$D/backlog/server.sock" >"$D/backlog-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
wait_log "$D/backlog-foreign.log" ready
I=$(stat -f %i "$D/backlog/server.sock")
start_sup backlog
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && ! grep -q "owned server started" "$D/backlog.log" && kill -0 "$F" 2>/dev/null && [ "$(stat -f %i "$D/backlog/server.sock")" = "$I" ]' 'full-backlog foreign listener is refused with inode unchanged'
kill -TERM "$F"; wait "$F" 2>/dev/null || :
fi

if want canonical; then
mkdir -p "$D/canonical/dir"
ln -s "$D/canonical/dir" "$D/canonical/link"
index=0
for path in "$D/canonical/dir/../dir/server.sock" "$D/canonical/link/server.sock"; do
  index=$((index + 1))
  env ICUDA_OWNER_TEST_LOCK="$D/canonical.lock" ICUDA_OWNER_TEST_IOREG="$D/ioreg" "$SUP" --server "$B/FakeTinyGPU" \
    --snapshot-dir "$D/canonical" --server-wait-ms 800 --bmclear "$B/icuda-bmclear" --sock "$path" -- \
    "$B/icudad" --confirm-start --listen "$D/canonical/icudad.sock" 2>"$D/canonical-$index.log" & P=$!; PIDS+=("$P")
  wait_exit "$P" 250
  check '[ "$ST" = 2 ] && grep -q "canonical" "$D/canonical-$index.log" && ! grep -q "owned server started" "$D/canonical-$index.log"' 'noncanonical socket path is refused before starting a server'
  if [ "$ST" = 124 ]; then kill -KILL "$P" 2>/dev/null || :; wait "$P" 2>/dev/null || :; fi
  S1=$(server_pid "$D/canonical-$index.log")
  [ -n "$S1" ] && stop_private_server "$S1" "$path"
done
fi

if want held; then
printf '#!/bin/sh\nexec /bin/sleep 30\n' > "$D/held-clear"
chmod +x "$D/held-clear"
OWNER_CLEAR="$D/held-clear" start_sup held ICUDA_OWNER_HELD_PIDFILE="$D/held.held-pids"
wait_log "$D/held.log" 'owned server socket ready'
I=$(stat -f %i "$D/held/server.sock" 2>/dev/null || :)
wait_exit "$SPID" 800
H=$(head -1 "$D/held.held-pids" 2>/dev/null || :)
check '[ "$ST" = 3 ] && [ -n "$I" ] && [ "$(stat -f %i "$D/held/server.sock" 2>/dev/null)" = "$I" ] && [ "$(grep -c "owned server started" "$D/held.log")" = 1 ] && grep -q "refusing to remove socket: it is held" "$D/held.log" && [ -n "$H" ] && kill -0 "$H" 2>/dev/null' 'a child holding the dead server listener prevents unlink and replacement'
for H in $(cat "$D/held.held-pids" 2>/dev/null); do
  if [ "$(ps -o comm= -p "$H" 2>/dev/null | tr -d ' ')" = sleep ] && lsof -n -p "$H" 2>/dev/null | grep -Fq "$D/held/server.sock"; then kill -KILL "$H" 2>/dev/null || :; fi
done
fi

if want pty-survival; then
start_sup pty-survival MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=bmstuck ICUDA_OWNER_WRITE_TRIGGER="$D/pty.trigger"
wait_exit "$SPID" 300
S1=$(server_pid "$D/pty-survival.log")
: > "$D/pty.trigger"
wait_log "$D/pty-survival.log" 'fake-owned-server: output after supervisor exit' || :
check '[ "$ST" = 3 ] && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null && grep -q "fake-owned-server: output after supervisor exit" "$D/pty-survival.log"' 'server stdout remains usable and reaches the log after supervisor exit 3'
[ -n "$S1" ] && stop_private_server "$S1" "$D/pty-survival/server.sock"
wait_log "$D/pty-survival.log" 'PTY logger .* ended' || :
check 'grep -q "PTY logger .* ended" "$D/pty-survival.log"' 'the detached logger exits after the server closes the PTY slave'
fi

if want logger-fail; then
start_sup logger-fail ICUDA_OWNER_TEST_LOGGER_FAIL=1
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "detached PTY logger could not start" "$D/logger-fail.log" && ! grep -q "owned server started" "$D/logger-fail.log" && ! [ -e "$D/logger-fail/server.sock" ]' 'logger setup failure refuses before starting a server'
fi

if want timeout; then
start_sup timeout ICUDA_OWNER_FAKE_NO_SOCKET=1
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "socket did not appear" "$D/timeout.log" && ! grep -q "icudad started" "$D/timeout.log"' 'missing socket times out without starting icudad'
S1=$(server_pid "$D/timeout.log")
[ -n "$S1" ] && stop_private_server "$S1" "$D/timeout/server.sock"

fi

if want normal; then
start_sup normal
wait_log "$D/normal.log" 'upstream session 1 confirmed in'
A=$(server_pid "$D/normal.log")
check '[ -n "$A" ] && kill -0 "$A" 2>/dev/null && grep -q "owned-server clear verified" "$D/normal.log" && grep -q "fake-owned-server: stdout is a tty: yes" "$D/normal.log"' 'server starts with a PTY and clear verifies before icudad'
check 'grep -Eq "^[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3} icuda-supervise\\[[0-9]+\\]: owned-server clear verified" "$D/normal.log"' 'supervisor log lines carry millisecond timestamps'

mkdir -p "$D/locked"
env ICUDA_OWNER_TEST_LOCK="$D/normal.lock" ICUDA_OWNER_TEST_IOREG="$D/ioreg" "$SUP" --server "$B/FakeTinyGPU" \
 --snapshot-dir "$D/locked" --server-wait-ms 800 --bmclear "$B/icuda-bmclear" --sock "$D/locked/server.sock" -- \
 "$B/icudad" --confirm-start --listen "$D/locked/icudad.sock" 2>"$D/locked.log"; ST=$?
check '[ "$ST" = 2 ] && grep -q "ownership lock" "$D/locked.log" && ! grep -q "owned server started" "$D/locked.log"' 'card-wide lock excludes a second cooperating starter'
kill -TERM "$SPID"; wait_exit "$SPID"
C=$(grep -n 'icudad exited 0: its own verified clear' "$D/normal.log" | tail -1 | cut -d: -f1)
S=$(grep -n 'owned server stopped after' "$D/normal.log" | tail -1 | cut -d: -f1)
check '[ "$ST" = 0 ] && [ -n "$C" ] && [ -n "$S" ] && [ "$C" -lt "$S" ] && ! kill -0 "$A" 2>/dev/null' 'normal stop clears icudad before stopping owned server'

fi

if want keepsock; then


start_sup keepsock MOCK_TG_KEEP_SOCK_ON_TERM=1
wait_log "$D/keepsock.log" 'upstream session 1 confirmed in'
A=$(server_pid "$D/keepsock.log")
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 0 ] && [ -n "$A" ] && ! kill -0 "$A" 2>/dev/null && ! [ -e "$D/keepsock/server.sock" ] && grep -q "removed the stopped server.s socket" "$D/keepsock.log"' 'a verified stop removes the socket a SIGTERMed server left behind'
mv "$D/keepsock.log" "$D/keepsock-first.log"
start_sup keepsock MOCK_TG_KEEP_SOCK_ON_TERM=1
wait_log "$D/keepsock.log" 'upstream session 1 confirmed in'
check 'grep -q "upstream session 1 confirmed in" "$D/keepsock.log" && ! grep -q "refusing to start server" "$D/keepsock.log"' 'the next start after such a stop is not refused'
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 0 ] && ! [ -e "$D/keepsock/server.sock" ]' 'the second stop also leaves no socket behind'
fi

if want restart; then
start_sup restart MOCK_TG_PCI_COMMAND=0x6
wait_log "$D/restart.log" 'upstream session 1 confirmed in'
"$B/owner-hold-client" "$D/restart/icudad.sock" >"$D/restart.client" 2>&1 & C=$!; PIDS+=("$C")
wait_log "$D/restart.client" 'mastering and mapped'
check 'grep -q "CFG_WRITE PCI_COMMAND .*bus master on" "$D/restart.log"' 'server death is exercised while a client has mastering on and DMA mapped'
S1=$(server_pid "$D/restart.log")
[ -n "$S1" ] && [ "$(ps -o ppid= -p "$S1" | tr -d ' ')" = "$SPID" ] && kill -KILL "$S1"
wait_log "$D/restart.log" 'restarting owned server immediately'
for ((i=0;i<600;i++)); do [ "$(grep -c 'upstream session 1 confirmed in' "$D/restart.log")" -ge 2 ] && break; sleep .02; done
S2=$(server_pid "$D/restart.log")
check '[ -n "$S1" ] && [ -n "$S2" ] && [ "$S1" != "$S2" ] && [ "$(grep -c "owned-server clear verified" "$D/restart.log")" -ge 2 ] && [ "$(grep -c "upstream session 1 confirmed in" "$D/restart.log")" -ge 2 ]' 'server death causes immediate restart and verified clear before next daemon'
check 'grep -q "owned server (pid $S1) died of SIGKILL" "$D/restart.log"' 'server death records the signal and child pid'
[ -n "$S2" ] && [ "$(ps -o ppid= -p "$S2" | tr -d ' ')" = "$SPID" ] && kill -KILL "$S2"
wait_exit "$SPID"
check '[ "$ST" = 3 ] && grep -q "restart limit reached" "$D/restart.log" && [ "$(grep -c "owned server started" "$D/restart.log")" = 2 ]' 'second server death stops at restart limit'
check '[ "$(find "$D/restart" -name "dart-*.txt" | wc -l | tr -d " ")" = 4 ] && [ "$(grep -l "pci-dart-error-data" "$D/restart"/dart-*.txt | wc -l | tr -d " ")" = 4 ]' 'immediate and five-second DART snapshots are written for both deaths'
check '! grep -q "unrelated-private-property" "$D/restart"/dart-*.txt' 'snapshots omit unrelated registry data'
T0=$(stat -f %m "$D/restart"/dart-*-1-0s.txt)
T5=$(stat -f %m "$D/restart"/dart-*-1-5s.txt)
check '[ $((T5 - T0)) -ge 4 ]' 'the second snapshot is delayed approximately five seconds'

fi

if want signal-death; then
start_sup signal-death MOCK_TG_PCI_COMMAND=0x6
wait_log "$D/signal-death.log" 'upstream session 1 confirmed in'
S1=$(server_pid "$D/signal-death.log")
if [ -n "$S1" ] && [ "$(ps -o ppid= -p "$S1" | tr -d ' ')" = "$SPID" ]; then
  kill -STOP "$SPID"
  kill -KILL "$S1"
  kill -TERM "$SPID"
  kill -CONT "$SPID"
fi
wait_exit "$SPID"
check '[ "$ST" = 0 ] && [ "$(grep -c "owned server started" "$D/signal-death.log")" = 2 ] && [ "$(grep -c "owned-server clear verified" "$D/signal-death.log")" = 2 ] && [ "$(grep -c "icudad started" "$D/signal-death.log")" = 1 ]' 'a stop racing server death still restarts and verifies the clear before stopping'
fi

if want snapfail; then
cat > "$D/ioreg-fail" <<'BADIO'
#!/bin/sh
exit 1
BADIO
chmod +x "$D/ioreg-fail"
start_sup snapfail ICUDA_OWNER_TEST_IOREG="$D/ioreg-fail"
wait_log "$D/snapfail.log" 'upstream session 1 confirmed in'
S1=$(server_pid "$D/snapfail.log")
[ -n "$S1" ] && [ "$(ps -o ppid= -p "$S1" | tr -d ' ')" = "$SPID" ] && kill -KILL "$S1"
for ((i=0;i<600;i++)); do [ "$(grep -c 'upstream session 1 confirmed in' "$D/snapfail.log")" -ge 2 ] && break; sleep .02; done
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 3 ] && grep -q "DART snapshot child .* failed" "$D/snapfail.log" && grep -q "icudad exited 0: its own verified clear" "$D/snapfail.log"' 'failed ioreg snapshot remains an attention exit after a verified stop'
fi

if want duplicate; then
start_sup duplicate
wait_log "$D/duplicate.log" 'upstream session 1 confirmed in'
"$B/owner-hold-client" "$D/duplicate/icudad.sock" >"$D/duplicate.client" 2>&1 & C=$!; PIDS+=("$C")
wait_log "$D/duplicate.client" 'mastering and mapped'
"$B/FakeTinyGPU" server "$D/duplicate-foreign.sock" >"$D/duplicate-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "ALERT: expected exactly owned server" "$D/duplicate.log" && grep -q "clear: PCI_COMMAND read 0x0006" "$D/duplicate.log" && grep -q "icudad exited 0: its own verified clear" "$D/duplicate.log" && kill -0 "$F" 2>/dev/null' 'duplicate detection clears an active mastering client and leaves the foreign server alive'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

fi

TEXT="$B/FakeTinyGPU server"
CANDIDATES='(^|/)FakeTinyGPU server([[:space:]]|$)'
holds_text() { local p; for p in "$@"; do case "$(ps -ww -o command= -p "$p" 2>/dev/null)" in *"$TEXT"*) ;; *) return 1 ;; esac; done; }
are_candidates() { local p c; c=" $(pgrep -f "$CANDIDATES" | tr '\n' ' ') "; for p in "$@"; do case "$c" in *" $p "*) ;; *) return 1 ;; esac; done; }
stop_decoys() { local p c; for p in "$@"; do c=$(pgrep -P "$p"); kill -KILL "$p" 2>/dev/null; wait "$p" 2>/dev/null; [ -n "$c" ] && kill -KILL $c 2>/dev/null; done; :; }

if want decoy-loop; then
start_sup decoy-loop
wait_log "$D/decoy-loop.log" 'upstream session 1 confirmed in'
bash -c 'while :; do pgrep -f "$0" >/dev/null; done' "$TEXT" "$D/decoy-loop" & P3=$!; PIDS+=("$P3")
sleep 3
check 'kill -0 "$SPID" 2>/dev/null && ! grep -q "ALERT" "$D/decoy-loop.log" && holds_text "$P3"' 'a pgrep loop for the server text started during a session does not end it'
stop_decoys "$P3"
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 0 ]' 'that session stops normally'
fi

if want decoy; then
perl -e 'sleep 60' "$TEXT" "$D/decoy" & P1=$!; PIDS+=("$P1")
/bin/sh -c 'sleep 60; :' "$TEXT" "$D/decoy" & P2=$!; PIDS+=("$P2")
bash -c 'while :; do pgrep -f "$0" >/dev/null; done' "$TEXT" "$D/decoy" & P3=$!; PIDS+=("$P3")
sleep .3
check 'holds_text "$P1" "$P2" "$P3" && are_candidates "$P1" "$P2" "$P3"' 'decoys hold the stand-in server text and are pgrep candidates'
start_sup decoy
wait_log "$D/decoy.log" 'upstream session 1 confirmed in'
sleep 3
check 'kill -0 "$SPID" 2>/dev/null && grep -q "upstream session 1 confirmed in" "$D/decoy.log" && ! grep -Eq "ALERT|refusing" "$D/decoy.log" && holds_text "$P1" "$P2" "$P3"' 'processes holding the server text but running another executable neither block the start nor end the session over six scans'
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 0 ] && grep -q "owned server stopped after a verified clear" "$D/decoy.log"' 'the session with decoys present stops normally'

mkdir -p "$D/decoy-refuse"
"$B/FakeTinyGPU" server "$D/decoy-refuse/foreign.sock" >"$D/decoy-refuse-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
for ((i=0;i<400;i++)); do [ -S "$D/decoy-refuse/foreign.sock" ] && break; sleep .01; done
start_sup decoy-refuse
wait_exit "$SPID"
check '[ "$ST" = 3 ] && grep -q "server process already exists" "$D/decoy-refuse.log" && ! grep -q "owned server started" "$D/decoy-refuse.log" && kill -0 "$F" 2>/dev/null' 'with decoys present a genuine foreign server still refuses the start'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

start_sup decoy-dup
wait_log "$D/decoy-dup.log" 'upstream session 1 confirmed in'
"$B/FakeTinyGPU" server "$D/decoy-dup-foreign.sock" >"$D/decoy-dup-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "ALERT: expected exactly owned server" "$D/decoy-dup.log" && grep -q "icudad exited 0: its own verified clear" "$D/decoy-dup.log" && kill -0 "$F" 2>/dev/null && holds_text "$P1" "$P2" "$P3"' 'with decoys present a genuine second server is still detected'
kill -TERM "$F"; wait "$F" 2>/dev/null || :
stop_decoys "$P1" "$P2" "$P3"
fi

if want exe-unknown; then
start_sup exe-unknown ICUDA_OWNER_TEST_EXE_UNKNOWN=1
wait_log "$D/exe-unknown.log" 'upstream session 1 confirmed in'
sleep 1.5
check 'kill -0 "$SPID" 2>/dev/null && ! grep -q "ALERT" "$D/exe-unknown.log"' 'a server whose executable cannot be read is still counted as the owned server'
kill -TERM "$SPID"; wait_exit "$SPID"
check '[ "$ST" = 0 ]' 'that session stops normally'
perl -e 'sleep 60' "$TEXT" "$D/exe-unknown" & P1=$!; PIDS+=("$P1")
sleep .3
start_sup exe-unknown-decoy ICUDA_OWNER_TEST_EXE_UNKNOWN=1
wait_exit "$SPID"
check 'holds_text "$P1" && [ "$ST" = 3 ] && grep -q "server process already exists" "$D/exe-unknown-decoy.log" && ! grep -q "owned server started" "$D/exe-unknown-decoy.log"' 'a candidate whose executable cannot be read is counted as a server'
stop_decoys "$P1"
fi

if want inode-stop; then
start_sup inode-stop
wait_log "$D/inode-stop.log" 'upstream session 1 confirmed in'
python3 -u -c 'import os,socket,sys,time; os.unlink(sys.argv[1]); s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(4); print("ready",flush=True); time.sleep(30)' "$D/inode-stop/server.sock" >"$D/inode-stop-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
wait_log "$D/inode-stop-foreign.log" ready
I=$(stat -f %i "$D/inode-stop/server.sock")
kill -TERM "$SPID"; wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "ALERT: server socket inode changed" "$D/inode-stop.log" && kill -0 "$F" 2>/dev/null && [ "$(stat -f %i "$D/inode-stop/server.sock")" = "$I" ]' 'a simultaneous stop and inode replacement preserve the foreign socket'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

fi

if want inode; then
start_sup inode
wait_log "$D/inode.log" 'upstream session 1 confirmed in'
python3 -u -c 'import os,socket,sys,time; os.unlink(sys.argv[1]); s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(4); print("ready",flush=True); time.sleep(30)' "$D/inode/server.sock" >"$D/inode-foreign.log" 2>&1 & F=$!; PIDS+=("$F")
wait_log "$D/inode-foreign.log" ready
I=$(stat -f %i "$D/inode/server.sock")
wait_exit "$SPID" 200
check '[ "$ST" = 3 ] && grep -q "ALERT: server socket inode changed" "$D/inode.log" && grep -q "icudad exited 0: its own verified clear" "$D/inode.log" && kill -0 "$F" 2>/dev/null && [ "$(stat -f %i "$D/inode/server.sock")" = "$I" ]' 'inode replacement clears icudad and preserves foreign listener and socket'
kill -TERM "$F"; wait "$F" 2>/dev/null || :

fi

if want uncleared; then
start_sup uncleared MOCK_TG_PCI_COMMAND=0x6 MOCK_TG_FAULT=bmstuck
wait_exit "$SPID" 200
S1=$(server_pid "$D/uncleared.log")
check '[ "$ST" = 3 ] && grep -q "owned-server clear NOT verified" "$D/uncleared.log" && ! grep -q "icudad started" "$D/uncleared.log" && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null && ! grep -q "owned server stopped after" "$D/uncleared.log" && ! grep -q "fake-owned-server: received stop signal" "$D/uncleared.log"' 'failed initial clear leaves owned server alive and unsignalled'
[ -n "$S1" ] && stop_private_server "$S1" "$D/uncleared/server.sock"

fi

if want clear-start; then
printf '#!/no-such-q9-interpreter\n' > "$D/bad-clear"
chmod +x "$D/bad-clear"
OWNER_CLEAR="$D/bad-clear" start_sup clear-start
wait_exit "$SPID" 200
S1=$(server_pid "$D/clear-start.log")
check '[ "$ST" = 3 ] && grep -q "clear could not start" "$D/clear-start.log" && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null && ! grep -q "owned server stopped after" "$D/clear-start.log" && ! grep -q "fake-owned-server: received stop signal" "$D/clear-start.log"' 'clear spawn failure leaves owned server alive and unsignalled'
[ -n "$S1" ] && stop_private_server "$S1" "$D/clear-start/server.sock"
fi

if want clear-timeout; then
printf '#!/bin/sh\nexec /bin/sleep 30\n' > "$D/slow-clear"
chmod +x "$D/slow-clear"
OWNER_CLEAR="$D/slow-clear" start_sup clear-timeout
wait_exit "$SPID" 1200
S1=$(server_pid "$D/clear-timeout.log")
check '[ "$ST" = 3 ] && grep -q "clear timed out" "$D/clear-timeout.log" && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null && ! grep -q "owned server stopped after" "$D/clear-timeout.log" && ! grep -q "fake-owned-server: received stop signal" "$D/clear-timeout.log"' 'clear timeout leaves owned server alive and unsignalled'
[ -n "$S1" ] && stop_private_server "$S1" "$D/clear-timeout/server.sock"
fi

if want clear-restart; then
cat > "$D/restart-clear" <<CLEAR
#!/bin/sh
if [ -e "$D/clear-ran" ]; then exit 1; fi
: > "$D/clear-ran"
exec "$B/icuda-bmclear" "\$@"
CLEAR
chmod +x "$D/restart-clear"
OWNER_CLEAR="$D/restart-clear" start_sup clear-restart
wait_log "$D/clear-restart.log" 'upstream session 1 confirmed in'
S1=$(server_pid "$D/clear-restart.log")
[ -n "$S1" ] && [ "$(ps -o ppid= -p "$S1" | tr -d ' ')" = "$SPID" ] && kill -KILL "$S1"
wait_exit "$SPID" 1000
S2=$(server_pid "$D/clear-restart.log")
check '[ "$ST" = 3 ] && [ -n "$S2" ] && [ "$S1" != "$S2" ] && grep -q "owned-server clear NOT verified" "$D/clear-restart.log" && kill -0 "$S2" 2>/dev/null && ! grep -q "owned server stopped after" "$D/clear-restart.log" && ! grep -q "fake-owned-server: received stop signal" "$D/clear-restart.log"' 'failed clear after restart leaves replacement alive and unsignalled'
[ -n "$S2" ] && stop_private_server "$S2" "$D/clear-restart/server.sock"
fi

if want unreaped-server; then
start_sup unreaped-server ICUDA_OWNER_TEST_UNREAP_SERVER=1
wait_exit "$SPID" 200
S1=$(server_pid "$D/unreaped-server.log")
check '[ "$ST" = 3 ] && grep -q "server state is unknown: not signalling it or restarting" "$D/unreaped-server.log" && ! grep -q "icudad started" "$D/unreaped-server.log" && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null' 'an unreapable server is not treated as dead or signalled'
[ -n "$S1" ] && stop_private_server "$S1" "$D/unreaped-server/server.sock"
fi

if want unreaped-clear; then
start_sup unreaped-clear ICUDA_OWNER_TEST_UNREAP_CLEAR=1
wait_exit "$SPID" 200
S1=$(server_pid "$D/unreaped-clear.log")
check '[ "$ST" = 3 ] && grep -q "clear helper could not be reaped" "$D/unreaped-clear.log" && ! grep -q "icudad started" "$D/unreaped-clear.log" && [ -n "$S1" ] && kill -0 "$S1" 2>/dev/null' 'an unreapable clear helper cannot authorize icudad or stop the server'
[ -n "$S1" ] && stop_private_server "$S1" "$D/unreaped-clear/server.sock"
fi

if want wedged; then
start_sup wedged MOCK_TG_FAULT=bmstuck
wait_log "$D/wedged.log" 'upstream session 1 confirmed in'
S1=$(server_pid "$D/wedged.log")
"$B/owner-hold-client" "$D/wedged/icudad.sock" >"$D/wedged.client" 2>&1 & C=$!; PIDS+=("$C")
wait_log "$D/wedged.client" 'mastering and mapped'
kill -KILL "$C"; wait "$C" 2>/dev/null || :
wait_log "$D/wedged.log" 'icudad: WEDGED'
kill -TERM "$SPID"; wait_exit "$SPID" 500
check '[ "$ST" = 3 ] && grep -q "no verified clear; not signalling the server" "$D/wedged.log" && kill -0 "$S1" 2>/dev/null' 'an unverified stop exits nonzero without deliberately stopping the server'
case "$(ps -ww -o command= -p "$S1" 2>/dev/null)" in *"$D/wedged/server.sock"*) kill -KILL "$S1" 2>/dev/null ;; esac
fi

printf 'owner-server-test: %d checks run, %d failed (logs in %s)\n' "$checks" "$fails" "$D"
[ "$checks" -gt 0 ] && [ "$fails" = 0 ]
