#!/bin/sh
# New file (no macuda origin).
set -eu

ICUDA="${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd)}"
BINDIR="${HELLO_BIN_DIR:-$ICUDA/build/cuda/sm_86/bin}"
SOCKET="${TINYNV_SOCKET:-$HOME/Library/Application Support/icuda/icudad.sock}"
FWDIR="${TINYNV_FW_DIR:-$ICUDA/build/firmware}"
APP="${TINYGPU_APP:-/Applications/TinyGPU.app/Contents/MacOS/TinyGPU}"

usage() {
  echo "usage: examples/hello-cuda/run.sh hello" >&2
  echo "       examples/hello-cuda/run.sh sm-map [outdir]" >&2
  exit 2
}

[ $# -ge 1 ] || usage
cmd="$1"
shift
case "$cmd" in
  hello)
    [ $# -eq 0 ] || usage
    bin="$BINDIR/hello_cuda"
    ;;
  sm-map)
    [ $# -le 1 ] || usage
    bin="$BINDIR/sm_map"
    if [ $# -eq 1 ] && [ ! -d "$1" ]; then
      echo "output directory not found: $1" >&2
      exit 1
    fi
    ;;
  *) usage ;;
esac

if [ ! -x "$bin" ]; then
  echo "$(basename "$bin") not found at $bin" >&2
  echo "build it first: bash examples/hello-cuda/build.sh, see examples/hello-cuda/README.md (or set HELLO_BIN_DIR)" >&2
  exit 1
fi
if [ ! -S "$SOCKET" ]; then
  echo "icudad socket not found at $SOCKET" >&2
  echo "is icudad running? check: pgrep -fl icudad" >&2
  exit 1
fi

exec nice -n 19 env \
  TINYNV_SOCKET="$SOCKET" \
  TINYNV_FW_DIR="$FWDIR" \
  TINYGPU_APP="$APP" \
  "$bin" "$@"
