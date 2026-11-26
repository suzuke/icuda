#!/bin/sh
# New file (no macuda origin).
set -eu

ICUDA="${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd)}"
BINDIR="${LLMC_BIN_DIR:-$ICUDA/build/cuda/sm_86/bin}"
DATA="${LLMC_DATA:-$HOME/icuda-data/llmc}"
SOCKET="${TINYNV_SOCKET:-$HOME/Library/Application Support/icuda/icudad.sock}"
FWDIR="${TINYNV_FW_DIR:-$ICUDA/build/firmware}"
APP="${TINYGPU_APP:-/Applications/TinyGPU.app/Contents/MacOS/TinyGPU}"

usage() {
  echo "usage: examples/llm-c/run.sh test" >&2
  echo "       examples/llm-c/run.sh train [train_gpt2fp32cu options]" >&2
  exit 2
}

[ $# -ge 1 ] || usage
cmd="$1"
shift
case "$cmd" in
  test)
    [ $# -eq 0 ] || usage
    bin="$BINDIR/test_gpt2fp32cu"
    need="gpt2_124M.bin gpt2_124M_debug_state.bin"
    ;;
  train)
    bin="$BINDIR/train_gpt2fp32cu"
    need="gpt2_124M.bin gpt2_tokenizer.bin dev/data/tinyshakespeare/tiny_shakespeare_train.bin dev/data/tinyshakespeare/tiny_shakespeare_val.bin"
    ;;
  *) usage ;;
esac

if [ ! -x "$bin" ]; then
  echo "$(basename "$bin") not found at $bin" >&2
  echo "build it first: cd $ICUDA && toolchain/fetch-llmc.sh && ICUDA_LIB_DIR=\$PWD/build/sm86 toolchain/build-llmc.sh --arch sm_86" >&2
  exit 1
fi
if [ ! -d "$DATA" ]; then
  echo "data directory not found at $DATA" >&2
  echo "download the starter pack there, see examples/llm-c/README.md (or set LLMC_DATA)" >&2
  exit 1
fi
for f in $need; do
  if [ ! -f "$DATA/$f" ]; then
    echo "missing $DATA/$f" >&2
    echo "download the starter pack, see examples/llm-c/README.md" >&2
    exit 1
  fi
done
if [ ! -S "$SOCKET" ]; then
  echo "icudad socket not found at $SOCKET" >&2
  echo "is icudad running? check: pgrep -fl icudad" >&2
  exit 1
fi

cd "$DATA"
exec nice -n 19 env \
  TINYNV_SOCKET="$SOCKET" \
  TINYNV_FW_DIR="$FWDIR" \
  TINYGPU_APP="$APP" \
  "$bin" "$@"
