#!/bin/bash
# End-to-end fault injection on private mock sockets. All signalled processes are started by this test.
set -u
B=$(cd "${1:?build directory}" && pwd)
D=$(mktemp -d /tmp/icuda-q5-integration.XXXXXX)
checks=0 fails=0
check() { checks=$((checks+1)); if ! eval "$1"; then fails=$((fails+1)); echo "FAIL: $2"; fi; }
wait_log() { local i=0; while ! grep -q "$2" "$1" 2>/dev/null && [ "$i" -lt 300 ]; do sleep 0.01; i=$((i+1)); done; grep -q "$2" "$1" 2>/dev/null; }
cat > "$D/dead" <<'CHILD'
#!/bin/sh
exec perl -e 'while (!-e $ARGV[0]) { select(undef, undef, undef, 0.01) } exit 1' "$Q5_READY"
CHILD
cat > "$D/live" <<'CHILD'
#!/bin/sh
exec perl -MIO::Socket::UNIX -e 'my $s=IO::Socket::UNIX->new(Peer=>$ARGV[0]) or die $!; open(my $f, ">", $ARGV[1]) or die $!; print $f "ready\n"; close($f); sleep 60' "$Q5_SOCK" "$Q5_READY"
CHILD
chmod +x "$D/dead" "$D/live"
for mode in dead live; do
  env MOCK_TG_TRACE=1 MOCK_TG_PCI_COMMAND=0x6 "$B/mock_tg" --listen "$D/$mode.sock" 2>"$D/$mode.mock" & MPID=$!
  for _ in $(seq 1 200); do [ -S "$D/$mode.sock" ] && break; sleep 0.01; done
  Q5_INJECT="$mode" Q5_SOCK="$D/$mode.sock" Q5_READY="$D/$mode.ready" "$B/icuda-supervise-unreaped-inject" --bmclear "$B/icuda-bmclear" --sock "$D/$mode.sock" --clear-deadline-ms 400 --no-clear-first -- "$D/$mode" 2>"$D/$mode.sup" & SPID=$!
  n=0; while kill -0 "$SPID" 2>/dev/null && [ "$n" -lt 200 ]; do sleep 0.05; n=$((n+1)); done
  if kill -0 "$SPID" 2>/dev/null; then
    case "$(ps -ww -o command= -p "$SPID" 2>/dev/null)" in *"$D/$mode.sock"*) kill -KILL "$SPID" 2>/dev/null ;; esac
    wait "$SPID" 2>/dev/null; status=124
  else wait "$SPID"; status=$?; fi
  if [ "$mode" = dead ]; then
    check '[ "$status" = 3 ] && grep -q "unreaped child; clear verified" "$D/$mode.sup" && grep -q "PCI_COMMAND=0x0002 after CFG_WRITE" "$D/$mode.mock"' "unreaped exited child runs a real verified mock clear and exits 3 (got $status)"
  else
    check '[ "$status" = 3 ] && grep -q "unreaped child; clear NOT verified" "$D/$mode.sup" && grep -q "exit 4: connected, but the first read was not answered" "$D/$mode.sup" && ! grep -q "after CFG_WRITE" "$D/$mode.mock"' "live old session queues the real clear and prevents writes (got $status)"
    IP=$(sed -n 's/.*icudad started, pid \([0-9]*\).*/\1/p' "$D/$mode.sup" | head -1)
    case "$(ps -ww -o command= -p "$IP" 2>/dev/null)" in *"$D/$mode.sock"*) kill -KILL "$IP" 2>/dev/null ;; esac
  fi
  if [ "$status" = 124 ] && [ "$mode" = dead ]; then
    IP=$(sed -n 's/.*icudad started, pid \([0-9]*\).*/\1/p' "$D/$mode.sup" | head -1)
    case "$(ps -ww -o command= -p "$IP" 2>/dev/null)" in *"$D/$mode.ready"*) kill -KILL "$IP" 2>/dev/null ;; esac
  fi
  case "$(ps -ww -o command= -p "$MPID" 2>/dev/null)" in *"$D/$mode.sock"*) kill "$MPID" 2>/dev/null ;; esac
  wait "$MPID" 2>/dev/null
done
printf 'supervise-unreaped-integration: %d checks run, %d failed (logs in %s)\n' "$checks" "$fails" "$D"
[ "$checks" -gt 0 ] && [ "$fails" = 0 ]
