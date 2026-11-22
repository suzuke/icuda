#!/bin/bash
# Pure evidence rules for the mock-rehearsed stage-3 card run. No device or socket access.
set -u
case ${1:-} in
  kill-mark)
    [ $# = 2 ] || exit 2
    case $2 in ''|*[!0-9]*) exit 2 ;; esac
    [ ${#2} -le 15 ] || exit 2
    date -r "$((10#$2 / 1000))" '+%Y-%m-%d %H:%M:%S'
    ;;
  split)
    [ $# = 3 ] || [ $# = 4 ] || exit 2
    [ $# = 3 ] || : > "$4"
    awk -v mark="$3" -v output="${4:-}" '
      BEGIN {
        date = "^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9] [0-9][0-9]:[0-9][0-9]:[0-9][0-9]$"
        if (mark !~ date) exit 2
      }
      /kernel\[0\]/ && /DART exception|_dartErrorHandler|InvalidPTE|PTE invalid|Read Response/ {
        when = substr($0, 1, 19)
        if (when !~ date) unknown++
        else if (when < mark) before++
        else { after++; if (output != "") print > output }
      }
      END { printf "%d %d %d\n", before, after, unknown; if (unknown) exit 1 }
    ' "$2"
    ;;
  preflight)
    [ $# = 3 ] || exit 2
    case $3 in ''|*[!0-9]*) exit 2 ;; esac
    [ "$3" -gt 0 ] && [ "$(tail -1 "$2")" = 'VERDICT: ABORT - do not touch the GPU [new DART error data]' ]
    ;;
  latency)
    [ $# = 3 ] || exit 2
    case $2 in ''|*[!0-9]*) exit 2 ;; esac
    case $3 in ''|*[!0-9]*) exit 2 ;; esac
    [ ${#2} -le 15 ] && [ ${#3} -le 15 ] || exit 2
    start=$((10#$2)); end=$((10#$3))
    [ "$end" -ge "$start" ] || exit 2
    elapsed=$((end - start))
    printf '%s\n' "$elapsed"
    [ "$elapsed" -le 5000 ]
    ;;
  *) exit 2 ;;
esac
