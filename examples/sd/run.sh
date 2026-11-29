#!/bin/sh
# New file (no macuda origin).
set -eu

ICUDA="${ICUDA:-$(cd "$(dirname "$0")/../.." && pwd)}"
SD="${SD_CLI:-$ICUDA/build/cuda/sm_86/bin/sd-cli}"
MODEL="${MODEL:-$ICUDA/models/sd/v1-5-pruned-emaonly.safetensors}"
SOCKET="${TINYNV_SOCKET:-$HOME/Library/Application Support/icuda/icudad.sock}"
FWDIR="${TINYNV_FW_DIR:-$ICUDA/build/firmware}"
APP="${TINYGPU_APP:-/Applications/TinyGPU.app/Contents/MacOS/TinyGPU}"
PROMPT="${PROMPT:-a photograph of an astronaut riding a horse}"
STEPS="${STEPS:-4}"
SEED="${SEED:-42}"
OUT="${OUT:-$PWD/sd-s$SEED.png}"

for a in "$@"; do
  case "$a" in
    -m|--model|--model=*|-p|--prompt|--prompt=*|--steps|--steps=*|-W|--width|--width=*|-H|--height|--height=*|\
    -s|--seed|--seed=*|--sampling-method|--sampling-method=*|--scheduler|--scheduler=*|--cfg-scale|--cfg-scale=*|\
    --rng|--rng=*|-o|--output|--output=*)
      echo "$a is set by run.sh (MODEL, PROMPT, STEPS, SEED, OUT and the card-run settings); do not pass it" >&2; exit 2 ;;
  esac
done
case "$STEPS" in ''|*[!0-9]*) echo "STEPS must be a positive integer (got '$STEPS')" >&2; exit 2;; esac
case "$SEED" in ''|*[!0-9]*) echo "SEED must be a non-negative integer (got '$SEED')" >&2; exit 2;; esac
[ "$STEPS" -gt 0 ] || { echo "STEPS must be a positive integer (got '$STEPS')" >&2; exit 2; }
if [ ! -x "$SD" ]; then
  echo "sd-cli not found at $SD" >&2
  echo "build it first: see examples/sd/README.md, Prerequisites (or set SD_CLI)" >&2
  exit 1
fi
if [ ! -S "$SOCKET" ]; then
  echo "icudad socket not found at $SOCKET" >&2
  echo "is icudad running? check: pgrep -fl icudad" >&2
  exit 1
fi
if [ ! -f "$MODEL" ]; then
  echo "model not found at $MODEL (set MODEL)" >&2
  exit 1
fi
if [ -e "$OUT" ]; then
  echo "$OUT already exists; set OUT or move it" >&2
  exit 1
fi

exec nice -n 19 env \
  TINYNV_SOCKET="$SOCKET" \
  TINYNV_FW_DIR="$FWDIR" \
  TINYGPU_APP="$APP" \
  "$SD" -m "$MODEL" -p "$PROMPT" --steps "$STEPS" -W 512 -H 512 -s "$SEED" \
  --sampling-method euler --scheduler discrete --cfg-scale 7.0 --rng cuda -o "$OUT" "$@"
