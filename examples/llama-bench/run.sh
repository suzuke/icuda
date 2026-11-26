#!/bin/sh
set -eu

ICUDA="${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd)}"
BENCH="${LLAMA_BENCH:-$ICUDA/build/cuda/sm_86/bin/llama-bench}"
MODEL="${MODEL:-$ICUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf}"
SOCKET="${TINYNV_SOCKET:-$HOME/Library/Application Support/icuda/icudad.sock}"
FWDIR="${TINYNV_FW_DIR:-$ICUDA/build/firmware}"
REPS="${REPS:-3}"
APP="${TINYGPU_APP:-/Applications/TinyGPU.app/Contents/MacOS/TinyGPU}"

if [ ! -x "$BENCH" ]; then
  echo "llama-bench not found at $BENCH" >&2
  echo "build it first: see examples/llama-bench/README.md, Prerequisites (or set LLAMA_BENCH)" >&2
  exit 1
fi
if [ ! -S "$SOCKET" ]; then
  echo "icudad socket not found at $SOCKET" >&2
  echo "is icudad running? check: pgrep -fl icudad" >&2
  exit 1
fi
if [ ! -f "$MODEL" ]; then
  echo "model not found at $MODEL" >&2
  exit 1
fi

exec nice -n 19 env \
  TINYNV_SOCKET="$SOCKET" \
  TINYNV_FW_DIR="$FWDIR" \
  TINYGPU_APP="$APP" \
  "$BENCH" -m "$MODEL" -r "$REPS" "$@"
