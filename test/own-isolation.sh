#!/bin/bash
# Two independent owntest processes at once; the second build may be another worktree.
set -u
A=$(cd "${1:?usage: own-isolation.sh BUILD [OTHER_BUILD]}" && pwd)
B=$(cd "${2:-$1}" && pwd)
D=$(mktemp -d /tmp/icuda-own-isolation.XXXXXX)
"$A/owntest" "$A" > "$D/a.log" 2>&1 &
a=$!
"$B/owntest" "$B" > "$D/b.log" 2>&1 &
b=$!
wait "$a"; ra=$?
wait "$b"; rb=$?
fails=0
for item in "a:$ra" "b:$rb"; do
  name=${item%%:*}; rc=${item#*:}
  if [ "$rc" != 0 ] || ! grep -Eq '^owntest: [1-9][0-9]* checks run, 0 failed' "$D/$name.log"; then
    fails=$((fails + 1))
    echo "FAIL: owntest $name (rc $rc; $D/$name.log)"
  fi
done
printf 'own-isolation: 2 checks run, %s failed (logs in %s)\n' "$fails" "$D"
[ "$fails" = 0 ]
