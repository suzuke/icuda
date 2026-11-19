#!/bin/bash
# clang --analyze over the ported driver, against the findings it already had in macuda (phase 1b skeleton).
#
# Every finding listed in libicuda/test/drv/analyze-baseline-{C,D}.txt was reported by the same analyzer on macuda
# 4dfe821's own files (same messages, lines offset by the port's header): no audit ran the analyzer, so none of them
# is triaged yet, and they are left for module work (libicuda/docs/port-status.md, "Static analyzer"). A baseline line
# is `ID|file|checker|message`, without the line number, so edits above a finding do not move it. The run fails on:
#   - a finding that is not in a baseline (a new one: fix it, never add it here without an AUDIT id and a reason);
#   - a baseline line whose finding is gone (fixed: delete the line in the same commit).
# A finding that occurs twice in a file is listed twice.
#   usage: analyze.sh CLANG_FLAGS... -- FILES...
set -u
flags=()
while [ $# -gt 0 ] && [ "$1" != -- ]; do flags+=("$1"); shift; done
shift
here=$(dirname "$0")
base=$(cat "$here"/analyze-baseline-*.txt | grep -v '^#' | sed '/^$/d' | cut -d'|' -f2- | sort)
got=""
for f in "$@"; do
  out=$(clang --analyze "${flags[@]}" -o /dev/null "$f" 2>&1 | grep 'warning:')
  [ -n "$out" ] && got="$got"$'\n'"$out"
done
# file|checker|message, the line and column dropped
norm=$(printf '%s\n' "$got" | sed '/^$/d' | sed -E 's/^([^:]+):[0-9]+:[0-9]+: warning: (.*) \[([^]]+)\]$/\1|\3|\2/' | sort)
new=$(comm -13 <(printf '%s\n' "$base") <(printf '%s\n' "$norm") | sed '/^$/d')
gone=$(comm -23 <(printf '%s\n' "$base") <(printf '%s\n' "$norm") | sed '/^$/d')
nbase=$(printf '%s\n' "$base" | sed '/^$/d' | wc -l | tr -d ' ')
rc=0
if [ -n "$new" ]; then
  echo "analyze: NEW clang --analyze findings in the driver (not in a baseline):"
  printf '%s\n' "$new" | sed 's/^/  /'
  printf '%s\n' "$got" | grep -F -f <(printf '%s\n' "$new" | cut -d'|' -f3) | sed 's/^/    /'
  rc=1
fi
if [ -n "$gone" ]; then
  echo "analyze: baseline findings no longer reported (fixed? delete their lines from $here/analyze-baseline-*.txt):"
  printf '%s\n' "$gone" | sed 's/^/  /'
  rc=1
fi
[ $rc -eq 0 ] && echo "analyze: the driver's $# files report only the $nbase known findings (libicuda/test/drv/analyze-baseline-*.txt)"
exit $rc
