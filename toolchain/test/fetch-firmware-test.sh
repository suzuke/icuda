#!/bin/bash
# toolchain/test/fetch-firmware-test.sh - fetch-firmware.sh keeps only pinned bytes, and its real manifest agrees with
# the hashes libicuda refuses to boot without. No network: a private manifest with file:// mirrors under a mktemp -d.
# Usage: fetch-firmware-test.sh [<repo root>]
set -u
R=$(cd "${1:-$(dirname "$0")/../..}" && pwd)
S=$R/toolchain/fetch-firmware.sh
T=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/fwfetch-test.XXXXXX")" && pwd -P) || exit 2
trap 'rm -rf -- "$T"' EXIT
checks=0 fails=0
check() { checks=$((checks + 1)); if ! eval "$1"; then fails=$((fails + 1)); echo "FAIL: $2"; fi; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
size() { wc -c < "$1" | tr -d ' '; }
COMMIT=0123456789abcdef0123456789abcdef01234567

# a fake upstream: two mirrors, three images for two families
mk_src() { mkdir -p "$T/$1/$COMMIT/nvidia/aa/gsp" "$T/$1/$COMMIT/nvidia/bb/gsp"; }
mk_src m1; mk_src m2
printf 'gsp-rm image bytes\n' > "$T/m1/$COMMIT/nvidia/aa/gsp/gsp-1.bin"
printf 'booter for aa\n' > "$T/m1/$COMMIT/nvidia/aa/gsp/booter-1.bin"
printf 'booter for bb, longer\n' > "$T/m1/$COMMIT/nvidia/bb/gsp/booter-1.bin"
cp -R "$T/m1/$COMMIT/nvidia" "$T/m2/$COMMIT/"
G=$T/m1/$COMMIT/nvidia/aa/gsp/gsp-1.bin A=$T/m1/$COMMIT/nvidia/aa/gsp/booter-1.bin B=$T/m1/$COMMIT/nvidia/bb/gsp/booter-1.bin
manifest() {   # $1 = file to write, $2... = mirror roots
  local f=$1; shift
  { echo "commit $COMMIT"; for m in "$@"; do echo "mirror file://$m/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@"; done
    echo "file aa,bb aa gsp-1.bin $(sha "$G") $(size "$G")"
    echo "file aa aa booter-1.bin $(sha "$A") $(size "$A")"
    echo "file bb bb booter-1.bin $(sha "$B") $(size "$B")"; } > "$f"
}
manifest "$T/man" "$T/m1"
run() { local d=$1; shift; bash "$S" --manifest "$T/man" --dest "$d" "$@" > "$T/out" 2>&1; }
nostage() { [ -z "$(find "$1" -name '.fetch.*' 2>/dev/null)" ]; }

# 1 a clean fetch
run "$T/d1"; rc=$?
check '[ $rc = 0 ] && [ "$(sha "$T/d1/nvidia/aa/gsp/gsp-1.bin")" = "$(sha "$G")" ] && [ -f "$T/d1/nvidia/aa/gsp/booter-1.bin" ] && [ -f "$T/d1/nvidia/bb/gsp/booter-1.bin" ] && nostage "$T/d1"' 'a clean fetch lands all three images, verified, and leaves no staging directory'
# 2 a second run fetches nothing, even with the mirror gone
mv "$T/m1" "$T/m1.away"; run "$T/d1"; rc=$?; mv "$T/m1.away" "$T/m1"
check '[ $rc = 0 ] && [ "$(grep -c "^fetch-firmware: have " "$T/out")" = 3 ] && ! grep -q fetching "$T/out"' 'verified images are not fetched again'
# 3 wrong bytes at the mirror: refused, nothing kept
cp "$G" "$T/G.good"; printf 'gsp-rm image bytez\n' > "$G"
run "$T/d3"; rc=$?
check '[ $rc != 0 ] && grep -q "HASH MISMATCH for aa/gsp-1.bin" "$T/out" && ! [ -e "$T/d3/nvidia/aa/gsp/gsp-1.bin" ] && nostage "$T/d3"' 'wrong bytes of the right size are refused and nothing is kept'
# 4 a wrong file already at the final name: left alone when the fetch fails, replaced when it verifies
mkdir -p "$T/d4/nvidia/aa/gsp"; echo stale > "$T/d4/nvidia/aa/gsp/gsp-1.bin"
run "$T/d4"; rc=$?
check '[ $rc != 0 ] && [ "$(cat "$T/d4/nvidia/aa/gsp/gsp-1.bin")" = stale ]' 'a failed fetch does not touch the file already there'
cp "$T/G.good" "$G"
run "$T/d4"; rc=$?
check '[ $rc = 0 ] && [ "$(sha "$T/d4/nvidia/aa/gsp/gsp-1.bin")" = "$(sha "$G")" ]' 'a wrong file at the final name is replaced by verified bytes'
# 5 the size pin: longer than pinned (curl stops or the gate refuses), shorter than pinned (the gate refuses)
printf 'gsp-rm image bytes\nmore\n' > "$G"; run "$T/d5"; rc=$?
check '[ $rc != 0 ] && ! [ -e "$T/d5/nvidia/aa/gsp/gsp-1.bin" ] && nostage "$T/d5"' 'an image longer than its pinned size is refused'
printf 'gsp' > "$G"; run "$T/d5"; rc=$?
check '[ $rc != 0 ] && ! [ -e "$T/d5/nvidia/aa/gsp/gsp-1.bin" ] && nostage "$T/d5"' 'an image shorter than its pinned size is refused'
cp "$T/G.good" "$G"
# 6 the second mirror serves what the first cannot
manifest "$T/man" "$T/nowhere" "$T/m2"
run "$T/d6"; rc=$?
check '[ $rc = 0 ] && grep -q "that mirror failed" "$T/out" && [ -f "$T/d6/nvidia/bb/gsp/booter-1.bin" ]' 'the next mirror is tried when one fails'
manifest "$T/man" "$T/nowhere"
run "$T/d6b"; rc=$?
check '[ $rc != 0 ] && grep -q "every mirror failed" "$T/out" && ! [ -e "$T/d6b/nvidia" ]' 'no mirror left: fails with nothing written'
manifest "$T/man" "$T/m1"
# 7 --chip takes one family's images (GSP-RM is shared)
run "$T/d7" --chip bb; rc=$?
check '[ $rc = 0 ] && [ -f "$T/d7/nvidia/aa/gsp/gsp-1.bin" ] && [ -f "$T/d7/nvidia/bb/gsp/booter-1.bin" ] && ! [ -e "$T/d7/nvidia/aa/gsp/booter-1.bin" ]' '--chip fetches that family only, with the shared image'
bash "$S" --manifest "$T/man" --dest "$T/d7" --chip zz > "$T/out" 2>&1; rc=$?
check '[ $rc = 2 ]' 'an unknown --chip is refused'
# 8 --from: by content, whatever the name; no match fails
mkdir -p "$T/local/x"; cp "$G" "$T/local/x/renamed.dat"; cp "$A" "$T/local/a.dat"; cp "$B" "$T/local/b.dat"; echo decoy > "$T/local/gsp-1.bin"
mv "$T/m1" "$T/m1.away"; run "$T/d8" --from "$T/local"; rc=$?; mv "$T/m1.away" "$T/m1"
check '[ $rc = 0 ] && [ "$(sha "$T/d8/nvidia/aa/gsp/gsp-1.bin")" = "$(sha "$G")" ] && grep -q "renamed.dat" "$T/out"' '--from takes an image by content, not by name, with no mirror'
rm "$T/local/x/renamed.dat"; run "$T/d8b" --from "$T/local"; rc=$?
check '[ $rc != 0 ] && grep -q "no file under" "$T/out" && ! [ -e "$T/d8b/nvidia/aa/gsp/gsp-1.bin" ]' '--from with no matching file fails; a same-named decoy is not taken'
# 9 --verify and --dry-run fetch nothing
run "$T/d9" --verify; rc=$?
check '[ $rc = 1 ] && ! [ -e "$T/d9" ]' '--verify on an empty destination exits 1 and creates nothing'
run "$T/d1" --verify; rc=$?
check '[ $rc = 0 ] && grep -q "all 3 image(s)" "$T/out"' '--verify passes on a complete tree'
echo x >> "$T/d1/nvidia/bb/gsp/booter-1.bin"; run "$T/d1" --verify; rc=$?
check '[ $rc = 1 ] && grep -q "MISSING OR WRONG: .*bb/gsp/booter-1.bin" "$T/out"' '--verify names an altered image'
run "$T/d9" --dry-run; rc=$?
check '[ $rc = 0 ] && ! [ -e "$T/d9" ] && [ "$(grep -c "would fetch" "$T/out")" = 3 ]' '--dry-run says what it would fetch and touches nothing'
# 10 the manifest is validated before anything is touched
bad() {   # $1 = description, rest = manifest lines
  local what=$1; shift; printf '%s\n' "$@" > "$T/bad"
  bash "$S" --manifest "$T/bad" --dest "$T/dbad" > "$T/out" 2>&1; local rc=$?
  check "[ $rc = 2 ] && ! [ -e \"$T/dbad\" ]" "bad manifest refused: $what"
}
GOODF="file aa aa gsp-1.bin $(sha "$G") $(size "$G")"
bad 'an http mirror' "commit $COMMIT" "mirror http://example.invalid/@CHIP@/@NAME@" "$GOODF"
bad 'a mirror without placeholders' "commit $COMMIT" "mirror https://example.invalid/fixed" "$GOODF"
bad 'a name with a slash' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "file aa aa ../x.bin $(sha "$G") $(size "$G")"
bad 'a name starting with a dot' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "file aa aa .hidden $(sha "$G") $(size "$G")"
bad 'a chip directory with a slash' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "file aa a/b gsp-1.bin $(sha "$G") $(size "$G")"
bad 'a short hash' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "file aa aa gsp-1.bin abc123 $(size "$G")"
bad 'a missing size' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "file aa aa gsp-1.bin $(sha "$G")"
bad 'an unknown line' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "$GOODF" "exec rm -rf /"
bad 'a bad commit' "commit zzz" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@" "$GOODF"
bad 'no file lines' "commit $COMMIT" "mirror file://$T/m1/@COMMIT@/nvidia/@CHIP@/gsp/@NAME@"
bash "$S" --manifest "$T/man" --dest relative/dir > "$T/out" 2>&1; rc=$?
check '[ $rc = 2 ]' 'a relative --dest is refused'

# 11 the real manifest against the driver: the same hashes, the same version, https only
RM=$R/toolchain/firmware.manifest
VER=$(sed -n 's/^#define TINYNV_FW_VER "\(.*\)"$/\1/p' "$R/libicuda/src/bringup/fw.h")
check '[ -n "$VER" ]' 'TINYNV_FW_VER is readable from fw.h'
msha=$(awk '$1 == "file" {print $5}' "$RM" | sort -u)
csha=$(grep -ohE '"[0-9a-f]{64}"' "$R/libicuda/src/bringup/flcn.c" "$R/libicuda/src/bringup/gsp.c" | tr -d '"' | sort -u)
check '[ -n "$msha" ] && [ "$msha" = "$csha" ]' 'the manifest pins exactly the hashes flcn.c and gsp.c pin (neither more nor fewer)'
check '[ "$(awk "\$1 == \"file\"" "$RM" | wc -l | tr -d " ")" = "$(printf "%s\n" "$msha" | wc -l | tr -d " ")" ]' 'no image is listed twice in the manifest'
check '! awk "\$1 == \"file\" {print \$4}" "$RM" | grep -qv -- "-$VER\.bin\$"' 'every image name carries the driver'"'"'s firmware version'
check '[ "$(awk "\$1 == \"mirror\"" "$RM" | wc -l | tr -d " ")" -ge 1 ] && ! awk "\$1 == \"mirror\" {print \$2}" "$RM" | grep -qv "^https://"' 'the real manifest has https mirrors only'
bash "$S" --dest "$T/dreal" --dry-run > "$T/out" 2>&1; rc=$?
check '[ $rc = 0 ] && [ "$(grep -c "would fetch" "$T/out")" = 10 ] && ! [ -e "$T/dreal" ]' 'the real manifest parses: a dry run lists 10 images and touches nothing'
bash "$S" --dest "$T/dreal" --chip ga102 --dry-run > "$T/out" 2>&1; rc=$?
check '[ $rc = 0 ] && [ "$(grep -c "would fetch" "$T/out")" = 4 ]' 'a GA10x card needs 4 images'

printf 'fetch-firmware-test: %d checks run, %d failed\n' "$checks" "$fails"
[ "$checks" -gt 0 ] && [ "$fails" = 0 ]
