#!/bin/bash
# toolchain/container-runtime.sh - print the Linux-container runtime that runs nvcc on this Mac.
# Origin: macuda cuda-shim/build/container-runtime.sh @ 4dfe821. Audit E/F row "build/container-runtime.sh": keep.
# Changes: none in behaviour; bash, --help. Which runtimes the pipeline actually accepts is decided in lib.sh
# (icb_runtime): Docker is tested, Apple's `container` is refused unless ICUDA_ALLOW_UNTESTED_RUNTIME=1.
#
# CONTAINER_RUNTIME=<cmd> (or the older DOCKER=<cmd>) forces one; otherwise Apple's `container` when installed, else docker.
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
