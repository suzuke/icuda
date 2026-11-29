#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/.." && pwd -P)
S=$R/examples/sd/run.sh
T=$(mktemp -d "/private/tmp/sd-run-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; sed 's/^/      /' "$T/o" | tail -3; fi; }

mkdir -p "$T/bin" "$T/home" "$T/work"
cat > "$T/bin/sd-cli" <<EOF
#!/bin/sh
printf '%s\n' "\$@" > "$T/args"
env > "$T/env"
EOF
chmod +x "$T/bin/sd-cli"
: > "$T/model.safetensors"
/usr/bin/python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])' "$T/sock"

run() {
  rm -f "$T/args" "$T/env"
  (cd "$T/work" && env -i HOME="$T/home" PATH=/usr/bin:/bin SD_CLI="$T/bin/sd-cli" MODEL="$T/model.safetensors" \
    TINYNV_SOCKET="$T/sock" TINYNV_FW_DIR="$T/fw" TINYGPU_APP="$T/app" "$@") > "$T/o" 2>&1
}

run SD_CLI="$T/bin/none" sh "$S"; rc=$?
check '[ "$rc" = 1 ] && grep -q "sd-cli not found" "$T/o" && [ ! -e "$T/args" ]' "refuses a missing binary (rc $rc)"
run TINYNV_SOCKET="$T/no-sock" sh "$S"; rc=$?
check '[ "$rc" = 1 ] && grep -q "socket not found" "$T/o" && [ ! -e "$T/args" ]' "refuses without the service socket (rc $rc)"
run TINYNV_SOCKET="$T/model.safetensors" sh "$S"; rc=$?
check '[ "$rc" = 1 ] && grep -q "socket not found" "$T/o" && [ ! -e "$T/args" ]' "refuses a plain file as the socket (rc $rc)"
run MODEL="$T/none.safetensors" sh "$S"; rc=$?
check '[ "$rc" = 1 ] && grep -q "model not found" "$T/o" && [ ! -e "$T/args" ]' "refuses a missing model (rc $rc)"
for v in 0 x 4x; do
  run STEPS="$v" sh "$S"; rc=$?
  check '[ "$rc" = 2 ] && grep -q "STEPS must be" "$T/o" && [ ! -e "$T/args" ]' "refuses STEPS='$v' (rc $rc)"
done
run SEED=-1 sh "$S"; rc=$?
check '[ "$rc" = 2 ] && grep -q "SEED must be" "$T/o" && [ ! -e "$T/args" ]' "refuses SEED=-1 (rc $rc)"
: > "$T/work/taken.png"
run OUT="$T/work/taken.png" sh "$S"; rc=$?
check '[ "$rc" = 1 ] && grep -q "already exists" "$T/o" && [ ! -e "$T/args" ]' "refuses to overwrite an existing image (rc $rc)"

for o in -o --output --output=x.png -m --model=x -p --steps --steps=9 -W -H -s --seed=1 --sampling-method --scheduler --cfg-scale --rng=std_default; do
  run sh "$S" -v "$o" "$T/work/taken.png"; rc=$?
  check '[ "$rc" = 2 ] && grep -q "is set by run.sh" "$T/o" && [ ! -e "$T/args" ]' "refuses $o among the extra arguments (rc $rc)"
done
run sh "$S" -v --threads 2; rc=$?
want="-m
$T/model.safetensors
-p
a photograph of an astronaut riding a horse
--steps
4
-W
512
-H
512
-s
42
--sampling-method
euler
--scheduler
discrete
--cfg-scale
7.0
--rng
cuda
-o
$T/work/sd-s42.png
-v
--threads
2"
check '[ "$rc" = 0 ] && [ "$(cat "$T/args")" = "$want" ]' "default run: the card-run arguments, then the extra ones (rc $rc)"
check 'grep -qx "TINYNV_SOCKET=$T/sock" "$T/env" && grep -qx "TINYNV_FW_DIR=$T/fw" "$T/env" && grep -qx "TINYGPU_APP=$T/app" "$T/env"' "passes the socket, firmware directory and TinyGPU path"
run PROMPT="a red fox" STEPS=20 SEED=7 OUT="$T/fox.png" sh "$S"; rc=$?
check '[ "$rc" = 0 ] && sed -n 4p "$T/args" | grep -qx "a red fox" && sed -n 6p "$T/args" | grep -qx 20 && sed -n 12p "$T/args" | grep -qx 7 && tail -1 "$T/args" | grep -qx "$T/fox.png"' "PROMPT, STEPS, SEED and OUT reach sd-cli (rc $rc)"

printf 'sd-run-test: %d checks run, %d failed\n' "$n" "$f"
[ "$f" = 0 ]
