#!/bin/bash


# Origin: macuda cuda-shim/build/build-backend-reg.sh @ 4dfe821.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
lb=""
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
    --dry-run) ICB_DRY=1;;
    --llama-build) lb=${2:?--llama-build needs a directory}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
[ -n "$lb" ] || icb_die "--llama-build is required"
icb_out
out=$ICB_OUT/ggml-backend-reg.cuda.o
cc=$lb/compile_commands.json
if [ "$ICB_DRY" = 1 ]; then
  echo "+ from $cc: the ggml-backend-reg.cpp entry, with -DGGML_USE_CUDA added and -o $out, run as an argv (no shell)"
  exit 0
fi
[ -f "$cc" ] || icb_die "no $cc: configure and build llama.cpp first (toolchain/llama.sh)"
python3 -I - "$cc" "$out" <<'PY'
import json, os, shlex, subprocess, sys
cc, out = sys.argv[1], sys.argv[2]
hits = [e for e in json.load(open(cc)) if os.path.basename(e["file"]) == "ggml-backend-reg.cpp"]
if len(hits) != 1:
    sys.exit(f"build-backend-reg: {len(hits)} entries for ggml-backend-reg.cpp in {cc}, expected 1")
e = hits[0]
argv = e["arguments"] if "arguments" in e else shlex.split(e["command"])
if argv.count("-o") != 1:
    sys.exit("build-backend-reg: the entry does not have exactly one -o")
argv[argv.index("-o") + 1] = out
argv = argv[:1] + ["-DGGML_USE_CUDA"] + argv[1:]
print("+ " + shlex.join(argv), file=sys.stderr)
sys.exit(subprocess.run(argv, cwd=e.get("directory") or None).returncode)
PY
icb_log "compiled $out ($(stat -f%z "$out") bytes)"
