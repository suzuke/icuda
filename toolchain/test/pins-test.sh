#!/bin/bash
# shellcheck disable=SC2016  # the $ in the sed programs below is sed's last-line address, not a shell expansion
# toolchain/test/pins-test.sh - pins.env holds pins only: an allowlist of keys, each once, values from the file alone,
# and nothing in it can loosen a check (ICUDA_ALLOW_*, ICUDA_CUDA_IMAGE). Checks run in the C locale.
# New file. Runs fetch-cuda-headers.sh --dry-run on a copy of the toolchain with a pins.env edited per case, and a
# stand-in `docker` on PATH that only logs (no container runtime is called). Prints "N checks run, F failed".
# Usage: pins-test.sh [<directory holding lib.sh, pins.env, container-runtime.sh, fetch-cuda-headers.sh>]
set -u
case "${1:-}" in -h|--help) sed -n '/^# [a-z]*\//,/^set -u/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0;; esac
tool=${1:-$(cd "$(dirname "$0")/.." && pwd -P)}
[ -f "$tool/lib.sh" ] && [ -f "$tool/pins.env" ] || { echo "no toolchain at $tool" >&2; exit 2; }
T=$(mktemp -d "${TMPDIR:-/tmp}/pins-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
mkdir -p "$T/bin" "$T/tc"
printf '#!/bin/sh\necho "docker $*" >> "%s/docker.log"\nexit 1\n' "$T" > "$T/bin/docker"; chmod +x "$T/bin/docker"
D=$(sed -n 's/^ICUDA_CUDA_IMAGE_DIGEST=//p' "$tool/pins.env")
n=0 f=0
# check <name> <expect pass|fail> <keyword> <sed program applied to pins.env, or ''> [env assignments...]
check() {
  local name=$1 want=$2 key=$3 prog=$4 out rc; shift 4
  cp "$tool/lib.sh" "$tool/container-runtime.sh" "$tool/fetch-cuda-headers.sh" "$T/tc/"
  if [ -n "$prog" ]; then sed -e "$prog" "$tool/pins.env" > "$T/tc/pins.env"; else cp "$tool/pins.env" "$T/tc/pins.env"; fi
  out=$(env -u ICUDA_ALLOW_UNPINNED -u ICUDA_CUDA_IMAGE -u ICUDA_CUDA_IMAGE_DIGEST PATH="$T/bin:$PATH" \
        CONTAINER_RUNTIME=docker ICUDA_OUT="$T/out" "$@" bash "$T/tc/fetch-cuda-headers.sh" --dry-run 2>&1); rc=$?
  n=$((n + 1))
  if { [ "$want" = pass ] && [ "$rc" -eq 0 ]; } || { [ "$want" = fail ] && [ "$rc" -ne 0 ]; }; then
    case "$out" in *"$key"*) echo "PASS  $name"; return;; esac
  fi
  f=$((f + 1)); echo "FAIL  $name (want $want with '$key'; rc=$rc)"; printf '%s\n' "$out" | tail -2 | sed 's/^/      /'
}
check control          pass "@$D"            ''
check allow_in_file    fail "not a pin key"  '/^ICUDA_CUDA_IMAGE_DIGEST=/d
$a\
ICUDA_ALLOW_UNPINNED=1'
check image_in_file    fail "not a pin key"  '/^ICUDA_CUDA_IMAGE_DIGEST=/d
$a\
ICUDA_ALLOW_UNPINNED=1\
ICUDA_CUDA_IMAGE=evil/image:latest'
check unknown_key      fail "not a pin key"  '$a\
ICUDA_SOMETHING=1'
check duplicate_key    fail "set twice"      '$a\
ICUDA_CUDA_IMAGE_DIGEST=sha256:1111111111111111111111111111111111111111111111111111111111111111'
check digest_from_env  fail "not pinned"     '/^ICUDA_CUDA_IMAGE_DIGEST=/d' ICUDA_CUDA_IMAGE_DIGEST="$D"
check upper_hex_utf8   fail "not pinned"     "s/^ICUDA_CUDA_IMAGE_DIGEST=.*/ICUDA_CUDA_IMAGE_DIGEST=sha256:$(printf '%s' "${D#sha256:}" | tr a-f A-F)/" LC_ALL=en_US.UTF-8
check allow_from_env   pass "UNPINNED CUDA image"  '/^ICUDA_CUDA_IMAGE_DIGEST=/d' ICUDA_ALLOW_UNPINNED=1
if [ -s "$T/docker.log" ]; then f=$((f + 1)); echo "FAIL  a dry run called docker:"; cat "$T/docker.log"; fi
echo "pins-test: $n checks run, $f failed"
[ "$f" -eq 0 ]
