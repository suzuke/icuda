#!/bin/bash
# Validate driver fixture inputs and resolve optional paths for the offline test runners.
set -euo pipefail
. "$(dirname "$0")/lib.sh"

required=${DRIVER_FIXTURE_DIR:-${ICUDA_OUT:-$ICB_ROOT/build/cuda}/driver-fixtures}
optional=${NV_FIXTURES:-$ICB_ROOT/test/fixtures-nvidia}
manifest=$ICB_DIR/driver-fixtures.manifest
tab=$(printf '\t')

verify() {
  local file=$1 expected=$2 actual
  [ -f "$file" ] || icb_die "not a regular fixture file: $file"
  actual=$(icb_sha256 "$file")
  [ "$actual" = "$expected" ] || icb_die "$file: expected sha256 $expected, got $actual"
}

case "${1:-}" in
  required|seeds) ;;
  optional) [ "$#" = 2 ] || icb_die "optional requires a fixture path";;
  *) icb_die "usage: bash toolchain/verify-driver-fixtures.sh required|seeds|optional <path>";;
esac
missing=0
while IFS="$tab" read -r path toolkit source source_sum command expected; do
  case "$path" in ''|'#'*) continue;; esac
  if [ "$1" = optional ]; then
    [ "$toolkit" = 12.8 ] && [ "$path" = "$2" ] || continue
    file=$optional/$path
    [ -e "$file" ] || [ -L "$file" ] || exit 3
    verify "$file" "$expected"
    printf '%s\n' "$file"
    exit 0
  fi
  if [ "$toolkit" = 13.0 ]; then
    file=$required/$path
    [ -f "$file" ] ||
      icb_die "missing $file; run bash toolchain/build-driver-fixtures.sh or set DRIVER_FIXTURE_DIR"
    verify "$file" "$expected"
    if [ "$1" = seeds ] && [[ "$path" = *.cubin ]]; then printf '%s\n' "$file"; fi
  elif [ "$1" = seeds ]; then
    file=$optional/$path
    if [ ! -e "$file" ] && [ ! -L "$file" ]; then
      if [ "$path" = fuzz-seeds/relaempty-sm90.bin ] && [ -f "$optional/$source" ]; then
        verify "$optional/$source" "$source_sum"
        file=${2:?provide the fuzz build directory}/relaempty-sm90.bin
        python3 "$ICB_DIR/derive-relaempty-seed.py" "$optional/$source" "$file"
      else
        printf 'SKIP fuzz_cubin: %s needs ptxas 12.8; supply it with NV_FIXTURES=<dir>\n' "$path" >&2
        missing=$((missing + 1))
        continue
      fi
    fi
    verify "$file" "$expected"
    printf '%s\n' "$file"
  fi
done < "$manifest"
case "$1" in
  optional) icb_die "unknown optional driver fixture: $2";;
  seeds) printf 'fuzz-d: %s optional seeds skipped\n' "$missing" >&2;;
esac
