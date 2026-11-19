#!/bin/bash
# toolchain/sdk.sh - print the macOS SDK this tree builds against: the first candidate that links a one-line program.
# Origin: macuda cuda-shim/build/sdk.sh @ 4dfe821. Audit E/F row "build/sdk.sh": fix (L16).
# Changes: the probe files come from mktemp -d (L16: was ${TMPDIR:-/tmp}/sdk-probe-$$, predictable when TMPDIR is
# unset) and are removed by a trap on the checked directory; the hardcoded 26.2/26.5 SDK candidates are gone (they
# named one machine's history), leaving SDKROOT, then xcrun's current SDK; --help, --dry-run.
#   SDKROOT, if set, is honoured or refused - never silently replaced.
set -eu
case "${1:-}" in
  -h|--help) sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
  --dry-run) echo "+ (probe) cc -isysroot \"\${SDKROOT:-\$(xcrun --sdk macosx --show-sdk-path)}\" <one-line program>"; exit 0;;
  '') ;;
  *) echo "usage: $0 [--help|--dry-run]" >&2; exit 2;;
esac
t=$(mktemp -d "${TMPDIR:-/tmp}/icuda-sdk.XXXXXX") || { echo "sdk.sh: mktemp failed" >&2; exit 1; }
trap 'rm -rf -- "$t"' EXIT
printf 'int main(void){return 0;}\n' > "$t/p.c"
links() { [ -f "$1/usr/lib/libSystem.B.tbd" ] && cc -isysroot "$1" "$t/p.c" -o "$t/p.out" >/dev/null 2>&1; }
if [ -n "${SDKROOT:-}" ]; then
  links "$SDKROOT" && { printf '%s\n' "$SDKROOT"; exit 0; }
  echo "sdk.sh: SDKROOT=$SDKROOT does not link a one-line program on this machine" >&2; exit 1
fi
sdk=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)
if [ -n "$sdk" ] && links "$sdk"; then printf '%s\n' "$sdk"; exit 0; fi
echo "sdk.sh: no macOS SDK on this machine links a one-line program; set SDKROOT to one that does" >&2; exit 1
