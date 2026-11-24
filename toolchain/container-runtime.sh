#!/bin/bash


# Origin: macuda cuda-shim/build/container-runtime.sh @ 4dfe821.
set -eu
case "${1:-}" in
  -h|--help) sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
  '') ;;
  *) echo "usage: $0 [--help]" >&2; exit 2;;
esac
rt=${CONTAINER_RUNTIME:-${DOCKER:-}}
if [ -z "$rt" ]; then
  if command -v container >/dev/null 2>&1; then rt=container; else rt=docker; fi
fi
printf '%s\n' "$rt"
