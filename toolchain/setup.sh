#!/bin/bash
# Prepare local CUDA inputs using only the pinned, already-present image.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
with_tests=0 force=0 dry=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --with-tests) with_tests=1;;
    --force) force=1;;
    --dry-run) dry=1;;
    *) icb_die "unknown argument: $1";;
  esac
  shift
done
run_step() { printf '+ bash %s' "$1"; shift; printf ' %s' "$@"; printf '\n'; bash "$ICB_DIR/$script" "$@"; }
if [ "$dry" = 1 ]; then
  printf '+ bash toolchain/fetch-cuda-headers.sh%s\n' "$([ "$force" = 0 ] || printf ' --force')"
  echo '+ bash toolchain/build-cubins.sh --install'
  [ "$with_tests" = 0 ] || echo '+ bash toolchain/build-driver-fixtures.sh'
  exit 0
fi
# Headers have their own image and completeness check; force bypasses it.
script=fetch-cuda-headers.sh
if [ "$force" = 1 ]; then
  run_step "toolchain/$script" --force
else
  header_log=$(bash "$ICB_DIR/$script" 2>&1) || { printf '%s\n' "$header_log" >&2; exit 1; }
  printf '%s\n' "$header_log"
  case "$header_log" in *'have '*) echo 'setup: have CUDA headers, verified image and completeness';; esac
fi
script=build-cubins.sh
if [ "$force" = 0 ] && bash "$ICB_DIR/verify-cubins.sh" >/dev/null 2>&1; then
  echo 'setup: have shim cubins, verified'
else
  run_step "toolchain/$script" --install
fi
if [ "$with_tests" = 1 ]; then
  script=build-driver-fixtures.sh
  if [ "$force" = 0 ] && bash "$ICB_DIR/verify-driver-fixtures.sh" required >/dev/null 2>&1; then
    echo 'setup: have driver fixtures, verified'
  else
    run_step "toolchain/$script"
  fi
fi
