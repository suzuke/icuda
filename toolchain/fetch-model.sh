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
if [ "${ICUDA_TEST_MODEL_URL+x}${ICUDA_TEST_MODEL_SHA256+x}${ICUDA_TEST_MODEL_SIZE+x}" ]; then
  icb_log "TEST OVERRIDE: not the pinned model"
fi
if [ "${ICUDA_TEST_MODEL_URL+x}" ]; then
  case "$ICUDA_TEST_MODEL_URL" in file://*) ;; *) icb_die "test model URL must be file://" ;; esac
fi
url=${ICUDA_TEST_MODEL_URL:-$ICUDA_MODEL_URL}
sha=${ICUDA_TEST_MODEL_SHA256:-$ICUDA_MODEL_SHA256}
size=${ICUDA_TEST_MODEL_SIZE:-$ICUDA_MODEL_SIZE}
case "$sha" in *[!0-9a-f]*|'') icb_die "invalid model sha256";; esac
[ ${#sha} -eq 64 ] || icb_die "invalid model sha256"
case "$size" in ''|*[!0-9]*) icb_die "invalid model size";; esac

dest=$(icb_contained_dest models "$dest") || icb_die "destination must be inside $ICB_ROOT/models"
out=$dest/$ICUDA_MODEL_NAME
part=
cleanup() { if [ -n "$part" ]; then rm -f -- "$part"; fi; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
size_of() { wc -c < "$1" | tr -d ' '; }
sha_of() { icb_sha256 "$1"; }
matches() { [ -f "$1" ] && [ ! -L "$1" ] && [ "$(size_of "$1")" = "$size" ] && [ "$(sha_of "$1")" = "$sha" ]; }

# Keep recent partials available to concurrent fetches. A full day gives
# even slow or temporarily stalled transfers time to complete.
if [ "$verify" = 0 ] && [ -d "$dest" ]; then
  find "$dest" -maxdepth 1 -type f \
    \( -name ".$ICUDA_MODEL_NAME.part.*" -o -name '.part.*' \) -mmin +1440 -print0 |
    while IFS= read -r -d '' stale; do
      rm -f -- "$stale"
      icb_log "removed stale model partial: $stale"
    done
fi

icb_log "model licence: apache-2.0"
if [ -e "$out" ] || [ -L "$out" ]; then
  if matches "$out"; then
    if [ "$(stat -f %Lp "$out")" != 644 ]; then
      chmod 0644 "$out"
      icb_log "corrected model mode to 0644: $out"
    fi
    icb_log "already there and verified: $out"
    exit 0
  fi
  icb_die "$out exists but does not match the pinned size/sha256; move it away, then rerun"
fi
[ "$verify" = 0 ] || icb_die "model missing: $out"
mkdir -p "$dest"
part=$(mktemp "$dest/.$ICUDA_MODEL_NAME.part.XXXXXX")
if [ -n "$from" ]; then
  [ -f "$from" ] || icb_die "--from file does not exist: $from"
  cp -- "$from" "$part"
else
  case "$url" in
    file://*) protocol='=file' ;;
    https://*) protocol='=https' ;;
    *) icb_die "model URL must be https" ;;
  esac
  curl -q -fL --retry 2 --proto "$protocol" --proto-redir "$protocol" -o "$part" -- "$url"
fi
got_size=$(size_of "$part"); got_sha=$(sha_of "$part")
if [ "$got_size" != "$size" ] || [ "$got_sha" != "$sha" ]; then
  icb_die "downloaded model mismatch: got $got_size bytes, sha256 $got_sha; expected $size bytes, $sha"
fi
chmod 0644 "$part"
mv -- "$part" "$out"
icb_log "verified and installed: $out"
