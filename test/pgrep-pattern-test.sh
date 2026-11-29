#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$R" || exit 2
hits=$(grep -rnE '/TinyGPU[ ]server' --include='*.sh' --include='*.py' --include='*.mk' --include=Makefile --include=icuda \
  Makefile icuda test tools bench examples toolchain launchd shim libicuda dext icudad mock 2>/dev/null)
n=$(find Makefile icuda test tools bench examples toolchain launchd shim libicuda dext icudad mock -type f \( -name '*.sh' -o -name '*.py' -o -name '*.mk' -o -name Makefile -o -name icuda \) | wc -l | tr -d ' ')
if [ "$n" -lt 20 ]; then echo "pgrep-pattern-test: only $n files scanned"; exit 1; fi
if [ -n "$hits" ]; then
  echo "pgrep-pattern-test: FAIL: a command line holding this text is counted as a second server by an icuda-supervise built before the executable check, which an installed job runs until replaced (launchd/README.md):"
  echo "$hits"
  exit 1
fi
echo "pgrep-pattern-test: $n files scanned, 0 hold the server's command-line text"
