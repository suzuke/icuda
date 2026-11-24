#!/bin/sh


# Origin: macuda tools/tinygpu-sentinel.sh @ 4dfe821.
# Pin from macuda install.sh and tinygrad-stable at the ported revision.
commits() { echo c0d024f9ff0e1dc8fdf217f255da7101d91e8323; }

caches() {
  { [ -n "${XDG_CACHE_HOME:-}" ] && echo "$XDG_CACHE_HOME/tinygrad"
    echo "$HOME/Library/Caches/tinygrad"; } | awk '!seen[$0]++'
}

case "${1:-check}" in
  check|create)
    cs=$(commits); [ -n "$cs" ] || { echo "   no TinyGPU commit pin found (install.sh, tinygrad*/): nothing to check"; exit 0; }
    missing=0


    tab=$(caches); IFS='
'
    for c in $tab; do for k in $cs; do
      f="$c/downloads/TinyGPU_$k.zip"
      if [ -f "$f" ]; then echo "   present: $f"
      elif [ "$1" = create ] && mkdir -p "$c/downloads" && : > "$f"; then echo "   created: $f"
      else echo "   MISSING: $f"; missing=1; fi
    done; done
    unset IFS
    [ $missing = 0 ] || { echo "   a tinygrad APL program run without APL_REMOTE_SOCK would \`pkill -f TinyGPU\` the serving server; fix: $0 create"; exit 1; } ;;
  *) echo "usage: $0 check|create"; exit 2 ;;
esac
