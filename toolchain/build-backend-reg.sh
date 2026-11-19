#!/bin/bash
# toolchain/build-backend-reg.sh - compile ggml's backend registry (ggml-backend-reg.cpp) with GGML_USE_CUDA on, from the
# llama.cpp CMake tree's own compile_commands.json, to <out>/ggml-backend-reg.cuda.o. link-llama.sh places it ahead of
# libggml.a so the archive's registry-less copy is never pulled.
# Origin: macuda cuda-shim/build/build-backend-reg.sh @ 4dfe821. Audit E/F row "build/build-backend-reg.sh": keep.
# Changes: the command is run by Python as an argv list (subprocess, no shell) instead of `eval` of a re-joined string;
# python3 -I; the cuda-metal mode is not ported (deferred with link-null-metal.sh, docs/build.md); relocatable paths.
# Usage: build-backend-reg.sh --llama-build <llama.cpp CMake build dir, e.g. llama.cpp/build-null> [--dry-run]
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
