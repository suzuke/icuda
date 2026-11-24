#!/bin/bash
# The cases added in a review round, run on libicuda as it was before that round's fix: each named case must FAIL
# there, on its own (it proves the case bites). The working tree's tests are compiled against `git archive REV`'s
# libicuda/ and common/ in BUILD/prev-REV.
#   usage: red_prev.sh BUILD REV "XPORTTEST CASES" "REPLAYTEST CASES"   (CC and CFLAGS from the environment)
set -u
b=$1 rev=$2 xcases=$3 rcases=$4
d=$b/prev-$rev
rm -rf "$d" && mkdir -p "$d" || exit 2
git archive "$rev" libicuda common | tar -x -C "$d" || { echo "red_prev: cannot archive $rev"; exit 2; }
echo "red_prev: $(git log -1 --format='libicuda %h %s' "$rev")"
src=("$d"/libicuda/src/*.c "$d/common/tgc.c" "$d/common/tg_conn.c" "$d/common/tg.c")
${CC:-cc} ${CFLAGS:-} -DXPORT_PREV -o "$d/xporttest" libicuda/test/xporttest.c "${src[@]}" -lpthread || exit 2
${CC:-cc} ${CFLAGS:-} -DREPLAY_PREV -o "$d/replaytest" libicuda/test/replaytest.c "${src[@]}" -lpthread || exit 2
bad=0
for c in $xcases; do
  if "$d/xporttest" "$b" "$c" >"$d/$c.txt" 2>&1; then echo "red_prev: $c PASSED on $rev: NOT AS EXPECTED"; bad=1
  else echo "red_prev: $c is RED on $rev"; fi
done
for c in $rcases; do
  if "$d/replaytest" "$c" >"$d/r-$c.txt" 2>&1; then echo "red_prev: replay $c PASSED on $rev: NOT AS EXPECTED"; bad=1
  else echo "red_prev: replay $c is RED on $rev"; fi
done
exit $bad
