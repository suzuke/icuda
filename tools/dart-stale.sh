#!/bin/sh


# Origin: macuda tools/dart-stale.sh @ 4dfe821.
STATE_DIR=${ICUDA_STATE_DIR:-$HOME/Library/Application Support/icuda}
SNAP=${DART_STALE:-$STATE_DIR/dart-stale}
DEXT_SEEN=${DEXT_SEEN:-$(dirname "$SNAP")/dext-seen}
[ "${1:-}" = "--clear" ] && { rm -f "$SNAP" "$DEXT_SEEN"; echo "cleared: the next dart error data will abort; the dext-instance record is forgotten and re-recorded at the next clean preflight"; exit 0; }
[ -n "${1:-}" ] || { echo "say why it is stale: tools/dart-stale.sh \"<reason>\""; exit 1; }
cur=$(ioreg -l -w0 2>/dev/null | grep -o '"pci-dart-error-data" = <[0-9a-f]*>' | head -1)
[ -n "$cur" ] || { echo "no pci-dart-error-data on the nub: nothing to record"; exit 1; }
mkdir -p "$(dirname "$SNAP")" || exit 1
{ printf 'when=%s\nwhy=%s\n' "$(date -Iseconds)" "$1"; echo "$cur"; } > "$SNAP"
echo "recorded as stale ($(printf '%s' "$cur" | wc -c | tr -d ' ') bytes of flag): $1"
