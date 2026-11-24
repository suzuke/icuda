#!/bin/bash
# Fetch the pinned demo/card-test model. Test-only ICUDA_TEST_MODEL_{URL,SHA256,SIZE} permit file:// fixtures.
set -euo pipefail
. "$(dirname "$0")/lib.sh"

from= dest=$ICB_ROOT/models verify=0
while [ $# -gt 0 ]; do
  case "$1" in
    --from) from=${2:?--from needs a local file}; shift ;;
    --dest) dest=${2:?--dest needs a directory}; shift ;;
    --verify) verify=1 ;;
    -h|--help) echo "usage: toolchain/fetch-model.sh [--from LOCAL_FILE] [--dest DIR] [--verify]"; exit 0 ;;
    *) icb_die "unknown argument: $1" ;;
  esac
  shift
done
icb_not_root
icb_load_pins
url=${ICUDA_TEST_MODEL_URL:-$ICUDA_MODEL_URL}
sha=${ICUDA_TEST_MODEL_SHA256:-$ICUDA_MODEL_SHA256}
size=${ICUDA_TEST_MODEL_SIZE:-$ICUDA_MODEL_SIZE}
case "$sha" in *[!0-9a-f]*|'') icb_die "invalid model sha256";; esac
[ ${#sha} -eq 64 ] || icb_die "invalid model sha256"
case "$size" in ''|*[!0-9]*) icb_die "invalid model size";; esac

mkdir -p "$ICB_ROOT/models"
parent=$(cd "$(dirname "$dest")" 2>/dev/null && pwd -P) || icb_die "destination parent does not exist: $(dirname "$dest")"
dest=$parent/$(basename "$dest")
case "$dest" in "$ICB_ROOT"/models|"$ICB_ROOT"/models/*) ;; *) icb_die "destination must be inside $ICB_ROOT/models";; esac
out=$dest/$ICUDA_MODEL_NAME
part=$dest/.$ICUDA_MODEL_NAME.part.$$
cleanup() { rm -f -- "$part"; }
trap cleanup EXIT INT TERM HUP
size_of() { wc -c < "$1" | tr -d ' '; }
sha_of() { icb_sha256 "$1"; }
matches() { [ -f "$1" ] && [ ! -L "$1" ] && [ "$(size_of "$1")" = "$size" ] && [ "$(sha_of "$1")" = "$sha" ]; }

icb_log "model licence: apache-2.0"
if [ -e "$out" ]; then
  matches "$out" && { icb_log "already there and verified: $out"; exit 0; }
  icb_die "$out exists but does not match the pinned size/sha256; move it away, then rerun"
fi
[ "$verify" = 0 ] || icb_die "model missing: $out"
mkdir -p "$dest"
if [ -n "$from" ]; then
  [ -f "$from" ] || icb_die "--from file does not exist: $from"
  cp -- "$from" "$part"
else
  case "$url" in file://*) [ -n "${ICUDA_TEST_MODEL_URL:-}" ] || icb_die "file:// is test-only";; https://*) ;; *) icb_die "model URL must be https";; esac
  curl -fL --retry 2 -o "$part" -- "$url"
fi
got_size=$(size_of "$part"); got_sha=$(sha_of "$part")
if [ "$got_size" != "$size" ] || [ "$got_sha" != "$sha" ]; then
  icb_die "downloaded model mismatch: got $got_size bytes, sha256 $got_sha; expected $size bytes, $sha"
fi
mv -- "$part" "$out"
icb_log "verified and installed: $out"
