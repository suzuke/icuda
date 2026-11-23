#!/bin/bash
# toolchain/fetch-firmware.sh - get the NVIDIA firmware images libicuda boots a card with, and keep only bytes that
# hash to toolchain/firmware.manifest's pins. Written for iCuda (macuda's cuda-shim/libtinynv/tools/fetch_firmware.sh
# @ 4dfe821 does the same job; nothing of it is copied). The images are NVIDIA's and never enter the repository.
#
# Usage: fetch-firmware.sh [--dest DIR] [--chip ga102|ad102|gb202|all] [--from DIR] [--verify] [--dry-run]
#   --dest DIR   where the tree goes (default <repo>/build/firmware): DIR/nvidia/<chip-dir>/gsp/<name>, the layout
#                libicuda reads (TINYNV_FW_DIR=DIR, ICUDA_FW_DIR=DIR for the tests, <prefix>/share/icuda/firmware in a release)
#   --chip X     only the images that card family needs (default all, about 64 MB, nearly all of it GSP-RM)
#   --from DIR   take the images from a local tree instead of the network: any file under DIR with the pinned size and
#                hash, whatever its name (a macuda checkout's third_party/firmware, another machine's copy)
#   --verify     check DEST against the pins and fetch nothing; exit 1 if anything is missing or wrong
#   --dry-run    say what would be fetched; touch nothing
#   --manifest F another manifest (the test suite's; file:// mirrors are accepted only with this option)
#
# The rules: a file reaches its final name only after its size and SHA-256 matched the pin (it is fetched into a
# staging directory inside DEST and renamed); a mismatch deletes the fetched bytes and fails; a wrong file already at
# the final name is replaced only by a verified one; mirrors are https only, bounded by the pinned size; nothing
# fetched is ever executed; no request carries anything about this machine beyond curl's defaults.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "fetch-firmware: $*" >&2; exit 2; }
say() { echo "fetch-firmware: $*"; }
DEST=$HERE/build/firmware CHIP=all FROM= VERIFY=0 DRY=0 MANIFEST=$HERE/toolchain/firmware.manifest TESTMAN=0
while [ $# -gt 0 ]; do
  case $1 in
    -h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    --dest) DEST=${2-}; shift ;;
    --chip) CHIP=${2-}; shift ;;
    --from) FROM=${2-}; shift ;;
    --manifest) MANIFEST=${2-}; TESTMAN=1; shift ;;
    --verify) VERIFY=1 ;;
    --dry-run) DRY=1 ;;
    *) die "unknown argument: $1 (see --help)" ;;
  esac
  shift
done
[ "$(id -u)" != 0 ] || die "refusing to run as root: nothing here needs it"
case $DEST in /*) ;; *) die "--dest must be an absolute path (got '$DEST')" ;; esac
[[ $CHIP =~ ^[a-z0-9]+$ ]] || die "--chip takes a card family or all (got '$CHIP')"
[ -z "$FROM" ] || [ -d "$FROM" ] || die "--from $FROM is not a directory"
[ -f "$MANIFEST" ] || die "no manifest at $MANIFEST"
if command -v shasum >/dev/null 2>&1; then sha_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
elif command -v sha256sum >/dev/null 2>&1; then sha_of() { sha256sum "$1" | cut -d' ' -f1; }
else die "neither shasum nor sha256sum is installed"; fi
size_of() { wc -c < "$1" | tr -d ' '; }

# ---- the manifest: validated in full before anything is touched ----
COMMIT= MIRRORS=() FILES=()
while IFS= read -r line || [ -n "$line" ]; do
  case $line in ''|'#'*) continue ;; esac
  # shellcheck disable=SC2086
  set -- $line
  case $1 in
    commit) [ $# = 2 ] && [[ $2 =~ ^[0-9a-f]{40}$ ]] || die "manifest: bad commit line: $line"; COMMIT=$2 ;;
    mirror)
      [ $# = 2 ] || die "manifest: bad mirror line: $line"
      case $2 in
        https://*) ;;
        file://*) [ "$TESTMAN" = 1 ] || die "manifest: a file:// mirror is for the test suite only: $2" ;;
        *) die "manifest: mirrors are https only: $2" ;;
      esac
      case $2 in *@CHIP@*@NAME@*|*@NAME@*@CHIP@*) ;; *) die "manifest: a mirror needs @CHIP@ and @NAME@: $2" ;; esac
      MIRRORS+=("$2") ;;
    file)
      [ $# = 6 ] || die "manifest: a file line has 6 fields: $line"
      [[ $2 =~ ^[a-z0-9]+(,[a-z0-9]+)*$ ]] || die "manifest: bad families '$2'"
      [[ $3 =~ ^[a-z0-9]+$ ]] || die "manifest: bad chip directory '$3'"
      [[ $4 =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || die "manifest: bad file name '$4'"
      [[ $5 =~ ^[0-9a-f]{64}$ ]] || die "manifest: bad sha256 for $4"
      [[ $6 =~ ^[1-9][0-9]{0,9}$ ]] || die "manifest: bad size for $4"
      FILES+=("$2 $3 $4 $5 $6") ;;
    *) die "manifest: unknown line: $line" ;;
  esac
done < "$MANIFEST"
[ ${#FILES[@]} -gt 0 ] || die "manifest: no file lines"
# --chip must name a family the manifest knows
FAMILIES=$(for e in "${FILES[@]}"; do printf '%s\n' "${e%% *}" | tr ',' '\n'; done | sort -u | tr '\n' ' ')
case " all $FAMILIES" in *" $CHIP "*) ;; *) die "--chip must be one of: all $FAMILIES(got '$CHIP')" ;; esac
[ -n "$FROM" ] || [ "$VERIFY" = 1 ] || { [ -n "$COMMIT" ] && [ ${#MIRRORS[@]} -gt 0 ]; } || die "manifest: no commit or no mirror to fetch from"

wanted() { case ",$1," in *",$CHIP,"*) return 0 ;; esac; [ "$CHIP" = all ]; }
matches() { [ -f "$1" ] && [ ! -L "$1" ] && [ "$(size_of "$1")" = "$3" ] && [ "$(sha_of "$1")" = "$2" ]; }
STAGE=
cleanup() { [ -z "$STAGE" ] || rm -rf -- "$STAGE"; }
trap cleanup EXIT

have=0 got=0 missing=0
for entry in "${FILES[@]}"; do
  # shellcheck disable=SC2086
  set -- $entry
  fams=$1 chip=$2 name=$3 sha=$4 size=$5
  wanted "$fams" || continue
  out=$DEST/nvidia/$chip/gsp/$name
  if matches "$out" "$sha" "$size"; then say "have $chip/$name"; have=$((have + 1)); continue; fi
  if [ "$VERIFY" = 1 ]; then
    say "MISSING OR WRONG: $out$([ -e "$out" ] && echo " (size $(size_of "$out"), sha256 $(sha_of "$out"); pinned $size, $sha)")"
    missing=$((missing + 1)); continue
  fi
  if [ "$DRY" = 1 ]; then
    if [ -n "$FROM" ]; then say "would look under $FROM for $chip/$name ($size bytes, sha256 $sha)"
    else say "would fetch $chip/$name ($size bytes) from ${MIRRORS[0]//@COMMIT@/$COMMIT}"; fi
    missing=$((missing + 1)); continue
  fi
  mkdir -p "$DEST"
  [ -n "$STAGE" ] || STAGE=$(mktemp -d "$DEST/.fetch.XXXXXX")
  part=$STAGE/$name.part
  rm -f -- "$part"
  ok=0
  if [ -n "$FROM" ]; then
    # by content, not by name: the pinned size narrows the candidates, the hash decides
    while IFS= read -r cand; do
      if matches "$cand" "$sha" "$size"; then cp -- "$cand" "$part"; ok=1; say "copying $chip/$name from $cand"; break; fi
    done < <(find "$FROM" -type f -size "${size}c" 2>/dev/null)
    [ "$ok" = 1 ] || die "no file under $FROM is $chip/$name ($size bytes, sha256 $sha)"
  else
    for m in "${MIRRORS[@]}"; do
      url=${m//@COMMIT@/$COMMIT}; url=${url//@CHIP@/$chip}; url=${url//@NAME@/$name}
      case $url in https://*) proto='=https' ;; *) proto='=file' ;; esac
      say "fetching $chip/$name ($size bytes) from $url"
      if curl --proto "$proto" --tlsv1.2 -fsSL --retry 3 --max-filesize "$size" -o "$part" -- "$url"; then ok=1; break; fi
      say "  that mirror failed (curl exit $?)"; rm -f -- "$part"
    done
    [ "$ok" = 1 ] || die "every mirror failed for $chip/$name"
  fi
  # the gate: only bytes with the pinned size and hash get the final name
  gsize=$(size_of "$part"); gsha=$(sha_of "$part")
  if [ "$gsize" != "$size" ] || [ "$gsha" != "$sha" ]; then
    rm -f -- "$part"
    die "HASH MISMATCH for $chip/$name: got $gsize bytes, sha256 $gsha; pinned $size bytes, $sha. Nothing was kept"
  fi
  mkdir -p "$(dirname "$out")"
  mv -f -- "$part" "$out"
  say "  verified $sha"
  got=$((got + 1))
done
cleanup; STAGE=
if [ "$VERIFY" = 1 ]; then
  [ "$missing" = 0 ] || { say "$missing image(s) missing or wrong under $DEST ($have verified)"; exit 1; }
  say "all $have image(s) under $DEST match their pins"; exit 0
fi
[ "$DRY" = 1 ] && { say "dry run: $have present and verified, $missing to get"; exit 0; }
say "$have already there, $got fetched and verified; firmware at $DEST"
say "use it with TINYNV_FW_DIR=$DEST (ICUDA_FW_DIR=$DEST for make test)"
