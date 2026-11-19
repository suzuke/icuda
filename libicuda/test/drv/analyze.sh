#!/bin/bash
# clang --analyze over the ported driver, against the findings it already had in macuda (phase 1b skeleton).
#
# Every finding listed in libicuda/test/drv/analyze-baseline-{C,D}.txt was reported by the same analyzer on macuda
# 4dfe821's own files (same messages, lines offset by the port's header): no audit ran the analyzer, so none of them
# is triaged yet, and they are left for module work (libicuda/docs/port-status.md, "Static analyzer"). A baseline line
# is `ID|file|function|checker|message`: the enclosing function (the last definition that starts at column 0 above the
# finding) instead of the line number, so edits above a finding do not move it, and fixing one finding while the same
# message appears in another function is a change, not a match. The run fails on:
#   - any compiler error, or clang exiting non-zero, for any file (a file that does not compile has no findings);
#   - a finding that is not in a baseline (a new one: fix it, never add it here without an AUDIT id and a reason);
#   - a baseline line whose finding is gone (fixed: delete the line in the same commit).
# A finding that occurs twice in one function is listed twice.
#   usage: analyze.sh CLANG_FLAGS... -- FILES...
set -u
flags=()
while [ $# -gt 0 ] && [ "$1" != -- ]; do flags+=("$1"); shift; done
shift
here=$(dirname "$0")
base=$(cat "$here"/analyze-baseline-*.txt | grep -v '^#' | sed '/^$/d' | cut -d'|' -f2- | sort)
got="" rc=0
for f in "$@"; do
  out=$(clang --analyze "${flags[@]}" -o /dev/null "$f" 2>&1)
  st=$?
  if [ $st -ne 0 ] || printf '%s\n' "$out" | grep -q 'error:'; then
    echo "analyze: clang failed on $f (exit $st):"
    printf '%s\n' "$out" | grep -E 'error:|fatal' | head -10 | sed 's/^/  /'
    rc=1
  fi
  w=$(printf '%s\n' "$out" | grep -E '^[^ ]+:[0-9]+:[0-9]+: warning:')
  [ -n "$w" ] && got="$got"$'\n'"$w"
done
# file|function|checker|message: the enclosing function looked up in the file, the line and column dropped
norm=$(printf '%s\n' "$got" | sed '/^$/d' | python3 -I -c '
import re, sys
defn = re.compile(r"^[A-Za-z_][\w \*]*?\b(\w+)\s*\(")
cache = {}
for line in sys.stdin:
    m = re.match(r"^([^:]+):(\d+):\d+: warning: (.*) \[([^]]+)\]$", line.rstrip("\n"))
    if not m:
        print("UNPARSED|" + line.rstrip("\n")); continue
    path, n, msg, chk = m.group(1), int(m.group(2)), m.group(3), m.group(4)
    if path not in cache: cache[path] = open(path).read().split("\n")
    src, fn = cache[path], "?"
    for i in range(n - 1, -1, -1):
        d = defn.match(src[i])
        if d and not src[i].rstrip().endswith(";"): fn = d.group(1); break
    print("|".join((path, fn, chk, msg)))
' | sort)
new=$(comm -13 <(printf '%s\n' "$base") <(printf '%s\n' "$norm") | sed '/^$/d')
gone=$(comm -23 <(printf '%s\n' "$base") <(printf '%s\n' "$norm") | sed '/^$/d')
nbase=$(printf '%s\n' "$base" | sed '/^$/d' | wc -l | tr -d ' ')
if [ -n "$new" ]; then
  echo "analyze: NEW clang --analyze findings in the driver (not in a baseline):"
  printf '%s\n' "$new" | sed 's/^/  /'
  rc=1
fi
if [ -n "$gone" ]; then
  echo "analyze: baseline findings no longer reported (fixed? delete their lines from $here/analyze-baseline-*.txt):"
  printf '%s\n' "$gone" | sed 's/^/  /'
  rc=1
fi
[ $rc -eq 0 ] && echo "analyze: the driver's $# files compile and report only the $nbase known findings (libicuda/test/drv/analyze-baseline-*.txt)"
exit $rc
