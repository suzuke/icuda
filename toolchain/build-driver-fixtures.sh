#!/bin/bash
# Build the driver's CUDA 13.0 fixtures in the pinned local image.
# Usage: bash toolchain/build-driver-fixtures.sh [--candidate] [--dry-run]
# --candidate writes comparison artifacts under driver-fixtures-candidate.
# The normal build publishes only files whose hashes match driver-fixtures.manifest.
set -euo pipefail
. "$(dirname "$0")/lib.sh"

name=driver-fixtures
seen_candidate=0 seen_dry=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --candidate) [ "$seen_candidate" = 0 ] || icb_die "usage: duplicate --candidate"; seen_candidate=1; name=driver-fixtures-candidate;;
    --dry-run) [ "$seen_dry" = 0 ] || icb_die "usage: duplicate --dry-run"; seen_dry=1; ICB_DRY=1;;
    *) icb_die "usage: bash toolchain/build-driver-fixtures.sh [--candidate] [--dry-run]";;
  esac
  shift
done
icb_not_root
icb_image
[ "$ICB_PINNED" = 1 ] || icb_die "the pinned CUDA image is required"
icb_runtime
[ "$(basename "$ICB_RT")" = docker ] || icb_die "Docker is required"
icb_check_image
icb_out

dest=${DRIVER_FIXTURE_DIR:-$ICB_ROOT/build/cuda/driver-fixtures}
[ "$name" != driver-fixtures-candidate ] || dest=$ICB_OUT/$name
if [ "$ICB_DRY" = 1 ]; then
  icb_container -v "<stage>/s:/s:ro" -v "<stage>/o:/o" -- /bin/bash -ec \
    'export PATH=/usr/local/cuda/bin:$PATH; nvcc --version | tee /o/nvcc-version.txt; cd /s; bash -e /s/build.sh'
  echo "+ verified fixture outputs -> $dest"
  exit 0
fi
stage=$(mktemp -d "$ICB_OUT/.driver-fixtures.XXXXXX")
trap 'icb_rm_rf "$stage"' EXIT
mkdir -p "$stage/s/spike" "$stage/o/spike"
icb_mountable "$stage"
sources=$ICB_ROOT/libicuda/test/drv/fixtures
manifest=$ICB_DIR/driver-fixtures.manifest
tab=$(printf '\t')

while IFS="$tab" read -r path toolkit source source_sum command expected; do
  case "$path" in ''|'#'*) continue;; esac
  [ "$toolkit" = 13.0 ] || continue
  [ "$(icb_sha256 "$sources/$source")" = "$source_sum" ] || icb_die "source hash mismatch: $source"
  cp "$sources/$source" "$stage/s/$source"
  printf '%s\n' "$command" >> "$stage/s/build.sh"
done < "$manifest"

icb_container -v "$stage/s:/s:ro" -v "$stage/o:/o" -- /bin/bash -ec \
  'export PATH=/usr/local/cuda/bin:$PATH; nvcc --version | tee /o/nvcc-version.txt; cd /s; bash -e /s/build.sh'

different=0
while IFS="$tab" read -r path toolkit source source_sum command expected; do
  case "$path" in ''|'#'*) continue;; esac
  [ "$toolkit" = 13.0 ] || continue
  [ -s "$stage/o/$path" ] || icb_die "missing compiler output: $path"
  actual=$(icb_sha256 "$stage/o/$path")
  if [ "$actual" = "$expected" ]; then
    printf 'MATCH   %s  %s\n' "$path" "$actual"
  else
    printf 'DIFFERS %s  expected %s  rebuilt %s\n' "$path" "$expected" "$actual"
    different=$((different + 1))
  fi
done < "$manifest"
[ "$different" -eq 0 ] || [ "$name" = driver-fixtures-candidate ] ||
  icb_die "$different outputs differ from $manifest"

mkdir -p "$dest/spike"
while IFS="$tab" read -r path toolkit _; do
  case "$path" in ''|'#'*) continue;; esac
  [ "$toolkit" = 13.0 ] || continue
  mv -f "$stage/o/$path" "$dest/$path"
done < "$manifest"
mv -f "$stage/o/nvcc-version.txt" "$dest/nvcc-version.txt"
printf 'build-driver-fixtures: %s differing outputs, files at %s\n' "$different" "$dest"
