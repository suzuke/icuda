#!/bin/bash
# New file (no macuda origin).
set -u
R=$(cd "$(dirname "$0")/.." && pwd -P)
T=$(mktemp -d "/private/tmp/icuda-cli-test.XXXXXX") || exit 2
trap 'rm -rf -- "$T"' EXIT
n=0; f=0
check() { n=$((n + 1)); if eval "$1"; then :; else f=$((f + 1)); echo "FAIL: $2"; cat "$T/o" "$T/e" 2>/dev/null | tail -4 | sed 's/^/      /'; fi; }

TR=$T/tree
mkdir -p "$TR/tools" "$TR/build/firmware" "$TR/examples/llama-server" "$TR/examples/sd" "$TR/examples/llama-bench" \
  "$T/bin" "$T/home/Library/Application Support/icuda" "$T/work" "$T/a b" "$T/fw" "$T/nogit"
cp "$R/icuda" "$TR/icuda"
chmod +x "$TR/icuda"
DEFSOCK="$T/home/Library/Application Support/icuda/icudad.sock"
mksock() { /usr/bin/python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])' "$1"; }
mksock "$DEFSOCK"
mksock "$T/a b/sock"
: > "$T/plain"

cat > "$TR/tools/preflight.sh" <<EOF
#!/bin/sh
: > "$T/pf-ran"
{ printf '%s\n' "\$#"; for a in "\$@"; do printf '<%s>\n' "\$a"; done; } > "$T/pf-args"
echo "-- stub preflight --"
case "\${PF_MODE:-ok}" in
  ok) echo "VERDICT: OK to proceed (one GPU step at a time)" ;;
  abort) echo "VERDICT: ABORT - do not touch the GPU [stub]"; exit 1 ;;
  abort0) echo "VERDICT: ABORT - do not touch the GPU [stub]" ;;
  notlast) echo "VERDICT: OK to proceed (one GPU step at a time)"; echo "trailing line" ;;
  rc) echo "VERDICT: OK to proceed (one GPU step at a time)"; exit 1 ;;
  none) echo "no verdict here" ;;
  exit3) exit 3 ;;
esac
EOF
printf '#!/bin/sh\n: > "%s/pf-alt"\necho "VERDICT: OK to proceed (one GPU step at a time)"\n' "$T" > "$T/pf-alt.sh"

for s in llama-server/serve.sh sd/run.sh llama-bench/run.sh; do
  cat > "$TR/examples/$s" <<EOF
#!/bin/sh
{ echo "$s"; printf '%s\n' "\$#"; for a in "\$@"; do printf '<%s>\n' "\$a"; done; } > "$T/pt-args"
exit \${STUB_RC:-0}
EOF
done

cat > "$T/bin/prog" <<EOF
#!/bin/sh
{ printf '%s\n' "\$#"; for a in "\$@"; do printf '<%s>\n' "\$a"; done; } > "$T/args"
env | sort > "$T/env"
ps -o nice= -p \$\$ | tr -d ' ' > "$T/nice"
echo PROG-STDOUT
exit \${PROG_RC:-0}
EOF
chmod +x "$T/bin/prog"
cp "$T/bin/prog" "$T/work/prog"
cp "$T/bin/prog" "$T/work/noexec"; chmod -x "$T/work/noexec"
mkdir -p "$T/work/adir" "$T/work/x=y"
cp "$T/bin/prog" "$T/work/x=y/prog"
for t in dirname readlink nice env sed tail grep cat; do ln -s "$(command -v $t)" "$T/nogit/$t"; done

touch "$T/stamp"
want() { { printf '%s\n' "$#"; for a in "$@"; do printf '<%s>\n' "$a"; done; } > "$T/want"; }
ic() {
  rm -f "$T/args" "$T/env" "$T/nice" "$T/pf-ran" "$T/pf-args" "$T/pf-alt" "$T/pt-args" "$T/o" "$T/e"
  (cd "$T/work" && env -i HOME="$T/home" PATH="$T/bin:/usr/bin:/bin" "$@") > "$T/o" 2> "$T/e"
}
ran() { [ -e "$T/args" ]; }
I=$TR/icuda

ic "$I"; rc=$?
check '[ "$rc" = 2 ] && grep -q "^usage: icuda" "$T/e" && [ ! -s "$T/o" ]' "no arguments: usage on stderr (rc $rc)"
ic "$I" help; rc=$?
check '[ "$rc" = 0 ] && grep -q "^usage: icuda" "$T/o" && grep -q "run \[--no-preflight\]" "$T/o"' "help: usage on stdout (rc $rc)"
ic "$I" frobnicate; rc=$?
check '[ "$rc" = 2 ] && grep -q "unknown command frobnicate" "$T/e" && grep -q "^usage" "$T/e"' "an unknown command prints usage (rc $rc)"
for c in quiesce smi install; do
  ic "$I" "$c" now; rc=$?
  check '[ "$rc" = 2 ] && [ "$(wc -l < "$T/e" | tr -d " ")" = 1 ] && grep -q "icuda $c: not implemented" "$T/e" && [ ! -e "$T/pf-ran" ] && [ ! -e "$T/pt-args" ]' \
    "$c: one line, not implemented, nothing run (rc $rc)"
done
check 'grep -q "docs/install.zh-TW.md" "$T/e" && grep -q "launchd/README.md" "$T/e"' "install points to the install guide and launchd/README.md"

ic "$I" version; rc=$?
check '[ "$rc" = 0 ] && grep -q "^icuda unknown ($TR)$" "$T/o"' "version outside a git checkout: unknown, rc 0 (rc $rc)"
rm -f "$T/o"; (env -i HOME="$T/home" PATH="$T/nogit:/bin" "$I" version > "$T/o" 2> "$T/e"); rc=$?
check '[ "$rc" = 0 ] && grep -q "^icuda unknown " "$T/o"' "version without git on PATH: unknown, rc 0 (rc $rc)"
if sha=$(git -C "$R" rev-parse --short HEAD 2>/dev/null); then
  ic "$R/icuda" version; rc=$?
  check '[ "$rc" = 0 ] && grep -q "$sha" "$T/o"' "version in this checkout names $sha (rc $rc)"
fi

ic "$I" doctor --selftest "a b"; rc=$?
check '[ "$rc" = 0 ] && printf "2\n<--selftest>\n<a b>\n" | cmp -s - "$T/pf-args" && grep -q "VERDICT: OK" "$T/o"' "doctor runs tools/preflight.sh with its arguments (rc $rc)"
ic PF_MODE=exit3 "$I" doctor; rc=$?
check '[ "$rc" = 3 ]' "doctor passes preflight's exit status through (rc $rc)"
ic PF_MODE=abort "$I" doctor; rc=$?
check '[ "$rc" = 1 ] && grep -q "VERDICT: ABORT" "$T/o"' "doctor shows an ABORT and exits 1 (rc $rc)"
ic ICUDA_PREFLIGHT="$T/pf-alt.sh" "$I" doctor; rc=$?
check '[ "$rc" = 0 ] && [ -e "$T/pf-alt" ] && [ ! -e "$T/pf-ran" ]' "doctor honours ICUDA_PREFLIGHT (rc $rc)"

AWK=("a b" "" "-x" "--no-preflight" "*" "$(printf 'l1\nl2')" "--" "TINYNV_SOCKET=evil")
ic "$I" run prog "${AWK[@]}"; rc=$?; want "${AWK[@]}"
check '[ "$rc" = 0 ] && cmp -s "$T/want" "$T/args"' "run passes awkward arguments through exactly (rc $rc)"
check '[ "$(cat "$T/o")" = PROG-STDOUT ]' "run: the program's stdout is all that reaches stdout"
check 'grep -qxF "TINYNV_SOCKET=$DEFSOCK" "$T/env" && grep -qxF "TINYNV_FW_DIR=$TR/build/firmware" "$T/env" && grep -qxF "TINYGPU_APP=/Applications/TinyGPU.app/Contents/MacOS/TinyGPU" "$T/env" && ! grep -q "^ICUDA_NULL_DEVICE" "$T/env"' \
  "run: default socket (with its space), firmware dir and TinyGPU app reach the program"
base=$(ps -o nice= -p $$ | tr -d ' '); exp=$((base + 19)); [ "$exp" -gt 20 ] && exp=20
check '[ "$(cat "$T/nice")" = "$exp" ]' "run: the program runs 19 nicer than the caller, at most 20 (caller $base, got $(cat "$T/nice"))"
check '[ -e "$T/pf-ran" ]' "run: preflight ran"
ic PROG_RC=7 "$I" run prog; rc=$?
check '[ "$rc" = 7 ]' "run passes the program's exit status through (rc $rc)"
ic TINYNV_SOCKET="$T/a b/sock" TINYNV_FW_DIR="$T/fw" TINYGPU_APP="$T/app" "$I" run ./prog x; rc=$?
check '[ "$rc" = 0 ] && grep -qxF "TINYNV_SOCKET=$T/a b/sock" "$T/env" && grep -qxF "TINYNV_FW_DIR=$T/fw" "$T/env" && grep -qxF "TINYGPU_APP=$T/app" "$T/env"' \
  "run: TINYNV_SOCKET, TINYNV_FW_DIR and TINYGPU_APP override the defaults, ./prog runs (rc $rc)"
ic "$I" run "$T/work/prog" -- --; rc=$?; want -- --
check '[ "$rc" = 0 ] && cmp -s "$T/want" "$T/args"' "run: an absolute path runs, dashes after it are the program's (rc $rc)"
ic "$I" run -- prog -v; rc=$?; want -v
check '[ "$rc" = 0 ] && cmp -s "$T/want" "$T/args"' "run -- prog: -- ends icuda's options (rc $rc)"

refuse() {
  local msg=$1 what=$2; shift 2
  ic "$@"; rc=$?
  check '[ "$rc" = 1 ] && grep -q "$msg" "$T/e" && ! ran' "refuses $what (rc $rc)"
}
refuse "program not found: nosuch" "a program not on PATH" "$I" run nosuch
refuse "program not found: echo" "a shell builtin that is no file on PATH" env PATH="$T/bin:$T/nogit" /bin/sh "$I" run echo hi
refuse "not executable: ./missing" "a missing path" "$I" run ./missing
refuse "not executable: ./noexec" "a file without the execute bit" "$I" run ./noexec
refuse "not executable: ./adir" "a directory" "$I" run ./adir
refuse "contains '='" "a program path with '=' in it" "$I" run ./x=y/prog
refuse "socket not found" "a missing socket" TINYNV_SOCKET="$T/no-sock" "$I" run prog
refuse "socket not found" "a plain file as the socket" TINYNV_SOCKET="$T/plain" "$I" run prog
refuse "socket not found" "ICUDA_NULL_DEVICE=0 as the card without a socket" ICUDA_NULL_DEVICE=0 TINYNV_SOCKET="$T/no-sock" "$I" run prog
refuse "firmware directory not found" "a missing firmware dir" TINYNV_FW_DIR="$T/no-fw" "$I" run prog
for m in abort abort0 notlast rc none; do
  refuse "preflight did not end in VERDICT: OK" "when preflight is $m" PF_MODE=$m "$I" run prog
done
refuse "preflight did not end in VERDICT: OK" "when preflight cannot run" ICUDA_PREFLIGHT="$T/no-preflight.sh" "$I" run prog
check '[ ! -e "$T/pf-ran" ] && [ ! -e "$T/args" ]' "a preflight that cannot run is a refusal, not a pass"
ic PF_MODE=abort "$I" run prog; check 'grep -q "VERDICT: ABORT" "$T/e"' "a refusal shows the tail of preflight's output"
ic "$I" run; rc=$?
check '[ "$rc" = 2 ] && grep -q "^usage" "$T/e" && ! ran' "run without a program prints usage (rc $rc)"
ic "$I" run --bogus prog; rc=$?
check '[ "$rc" = 2 ] && grep -q "unknown option --bogus" "$T/e" && ! ran' "run with an unknown option prints usage (rc $rc)"

ic PF_MODE=abort "$I" run --no-preflight prog "a b"; rc=$?; want "a b"
check '[ "$rc" = 0 ] && cmp -s "$T/want" "$T/args" && [ ! -e "$T/pf-ran" ]' "run --no-preflight skips preflight (rc $rc)"
refuse "socket not found" "--no-preflight without a socket" TINYNV_SOCKET="$T/no-sock" "$I" run --no-preflight prog

ic ICUDA_NULL_DEVICE=1 TINYNV_SOCKET="$T/no-sock" TINYNV_PCI=x TINYNV_FW_DIR="$T/no-fw" "$I" run prog y; rc=$?
check '[ "$rc" = 0 ] && grep -qx "ICUDA_NULL_DEVICE=1" "$T/env" && ! grep -q "^TINYNV_SOCKET=" "$T/env" && ! grep -q "^TINYNV_PCI=" "$T/env" && grep -qxF "TINYNV_FW_DIR=$T/no-fw" "$T/env" && grep -q "null device" "$T/e"' \
  "ICUDA_NULL_DEVICE=1: no socket or firmware needed, the program gets no TINYNV_SOCKET or TINYNV_PCI (rc $rc)"
check '[ -e "$T/pf-ran" ]' "ICUDA_NULL_DEVICE=1: preflight still runs, as in serve.sh"
refuse "preflight did not end in VERDICT: OK" "ICUDA_NULL_DEVICE=1 when preflight aborts" ICUDA_NULL_DEVICE=1 TINYNV_SOCKET="$T/no-sock" PF_MODE=abort "$I" run prog
ic ICUDA_NULL_DEVICE=1 TINYNV_SOCKET="$T/no-sock" PF_MODE=abort "$I" run --no-preflight prog; rc=$?
check '[ "$rc" = 0 ] && ran && [ ! -e "$T/pf-ran" ]' "ICUDA_NULL_DEVICE=1 with --no-preflight runs without preflight (rc $rc)"

mkdir -p "$T/pabs" "$T/prel" "$T/pchain"
ln -s "$TR/icuda" "$T/pabs/icuda"
ln -s ../tree/icuda "$T/prel/icuda"
ln -s ../prel/icuda "$T/pchain/icuda"
for p in pabs prel pchain; do
  rm -f "$T/pt-args"; (cd "$T/work" && env -i HOME="$T/home" PATH="$T/$p:/usr/bin:/bin" icuda serve status > "$T/o" 2> "$T/e"); rc=$?
  check '[ "$rc" = 0 ] && printf "llama-server/serve.sh\n1\n<status>\n" | cmp -s - "$T/pt-args"' "a $p symlink on PATH finds the tree (rc $rc)"
done
ic env PATH="$T/prel:$T/bin:/usr/bin:/bin" icuda run prog; rc=$?
check '[ "$rc" = 0 ] && [ -e "$T/pf-ran" ] && grep -qxF "TINYNV_FW_DIR=$TR/build/firmware" "$T/env"' "run through a relative symlink uses the tree's preflight and firmware (rc $rc)"

ic "$I" serve start "my model.gguf" -- -v ""; rc=$?
check '[ "$rc" = 0 ] && printf "llama-server/serve.sh\n5\n<start>\n<my model.gguf>\n<-->\n<-v>\n<>\n" | cmp -s - "$T/pt-args" && [ ! -e "$T/pf-ran" ]' "serve reaches serve.sh with its argv, no preflight of its own (rc $rc)"
ic "$I" serve; rc=$?
check '[ "$rc" = 0 ] && printf "llama-server/serve.sh\n0\n" | cmp -s - "$T/pt-args"' "serve with no arguments reaches serve.sh with none (rc $rc)"
ic STUB_RC=4 "$I" serve stop; rc=$?
check '[ "$rc" = 4 ]' "serve passes serve.sh's exit status through (rc $rc)"
ic "$I" sd --threads 4 "x y"; rc=$?
check '[ "$rc" = 0 ] && printf "sd/run.sh\n3\n<--threads>\n<4>\n<x y>\n" | cmp -s - "$T/pt-args" && [ ! -e "$T/pf-ran" ]' "sd reaches examples/sd/run.sh with its argv (rc $rc)"
ic STUB_RC=3 "$I" bench -p 512 ""; rc=$?
check '[ "$rc" = 3 ] && printf "llama-bench/run.sh\n3\n<-p>\n<512>\n<>\n" | cmp -s - "$T/pt-args" && [ ! -e "$T/pf-ran" ]' "bench reaches examples/llama-bench/run.sh with its argv and status (rc $rc)"

check '[ -z "$(find "$T/home" ! -type d ! -type s)" ] && [ -z "$(find "$TR" -newer "$T/stamp" ! -type d)" ]' "icuda wrote nothing into HOME or the tree"

echo "icuda-cli-test: $n checks run, $f failed"
[ "$f" = 0 ]
