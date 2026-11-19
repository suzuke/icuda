#!/bin/bash
# toolchain/link-llama.sh - link one llama.cpp CMake executable target against ggml's CUDA backend built through tinycc,
# the CUDA shim and libicuda, instead of macuda's libtinynv. CMake's own link line for the CPU-only static tree is
# replayed with, ahead of libggml.a: the CUDA registry object, libggml-cuda.a, the shim's cudart and cublas archives,
# libicuda.a, and LLVM's demangler.
# Origin: macuda cuda-shim/build/link-null.sh @ 4dfe821. Audit E/F row "build/link-null.sh": rewrite (M16).
# Changes (M16):
#   link.txt is parsed into an argv by Python's shlex and edited as a list (insert after argv[0], replace the -o operand,
#   insert before the one libggml.a); the result runs as an argv, never through sed + eval, so '&', '#' or spaces in a
#   path cannot corrupt it. A link.txt that is not exactly one plain command is refused.
#   no Homebrew Cellar retargeting and no /opt/homebrew: dylib dependencies are refused instead, before and after the
#   link (otool -L must list only /usr/lib and /System), unless ICUDA_ALLOW_DYLIB=1. Configure llama.cpp with
#   LLAMA_OPENSSL=OFF (toolchain/llama.sh does) so there is none.
#   precheck (macuda cuda-shim/Makefile `coverage`): every cuda*/cublas* symbol libggml-cuda.a needs is defined by the
#   shim archives, or nothing is linked; the output is written to a temporary name and renamed on success.
# Usage: link-llama.sh --arch A --llama-build <dir> --target-dir <e.g. tools/server> --target <e.g. llama-server> --out <file> [--dry-run]
# Environment:
#   ICUDA_LIB_DIR      directory holding the driver and shim archives (required)
#   ICUDA_DRIVER_LIB   driver archive name   (default libicuda.a; PLANNED name, the driver port is in progress)
#   ICUDA_CUDART_LIB   cudart shim archive   (default libicudart.a; PLANNED name)
#   ICUDA_CUBLAS_LIB   cublas shim archive   (default libicublas.a; PLANNED name)
#   ICUDA_ALLOW_DYLIB=1  accept non-system dylibs in the link (the binary is then not relocatable)
set -euo pipefail
. "$(dirname "$0")/lib.sh"

usage() { sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; }
arch=${ICUDA_ARCH:-} lb="" tdir="" target="" out=""
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0;;
    --dry-run) ICB_DRY=1;;
    --arch) arch=${2:?}; shift;;
    --llama-build) lb=${2:?}; shift;;
    --target-dir) tdir=${2:?}; shift;;
    --target) target=${2:?}; shift;;
    --out) out=${2:?}; shift;;
    *) icb_die "unknown argument: $1 (see --help)";;
  esac
  shift
done
icb_not_root
icb_arch "$arch"
[ -n "$lb" ] && [ -n "$tdir" ] && [ -n "$target" ] && [ -n "$out" ] || { usage >&2; exit 2; }
case "$target" in *[!A-Za-z0-9_.-]*) icb_die "bad target name: $target";; esac
case "/$tdir/" in */../*) icb_die "--target-dir must not contain ..";; esac
case "$out" in /*) ;; *) icb_die "--out must be an absolute path";; esac
: "${ICUDA_LIB_DIR:?set ICUDA_LIB_DIR to the directory with ${ICUDA_DRIVER_LIB:-libicuda.a} and the shim archives}"
icb_load_pins; icb_llvm; icb_out
GA=$ICB_OUT/$ICB_ARCH/libggml-cuda.a
REG=$ICB_OUT/ggml-backend-reg.cuda.o
DRV=$ICUDA_LIB_DIR/${ICUDA_DRIVER_LIB:-libicuda.a}
RT=$ICUDA_LIB_DIR/${ICUDA_CUDART_LIB:-libicudart.a}
BL=$ICUDA_LIB_DIR/${ICUDA_CUBLAS_LIB:-libicublas.a}
DEM=$ICB_LLVM/lib/libLLVMDemangle.a
linktxt=$lb/$tdir/CMakeFiles/$target.dir/link.txt
# static archive order: ggml-cuda needs ggml core and the shim; the shim needs the driver; demangle is the shim's
extra=("$REG" "$GA" "$RT" "$BL" "$DRV" "$DEM")
if [ "$ICB_DRY" = 1 ]; then
  sysroot='<sdk.sh>'
else
  sysroot=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}
  [ -f "$linktxt" ] || icb_die "no link line at $linktxt (build the target in the CPU-only tree first: toolchain/llama.sh)"
  for f in "${extra[@]}"; do [ -f "$f" ] || icb_die "missing link input $f"; done
  # coverage: what libggml-cuda.a needs from CUDA, the shim must define
  nm=$ICB_LLVM/bin/llvm-nm
  need=$("$nm" -u "$GA" 2>/dev/null | awk '{print $NF}' | grep -E '^_(cuda|cublas|__cuda)[A-Za-z_]' | sort -u)
  have=$("$nm" --defined-only "$RT" "$BL" 2>/dev/null | awk '$2 ~ /^[TD]$/ {print $3}' | sort -u)
  missing=$(comm -13 <(printf '%s\n' "$have") <(printf '%s\n' "$need") | sed '/^$/d')
  [ -z "$missing" ] || icb_die "the shim does not define symbols libggml-cuda.a needs:
$(printf '%s\n' "$missing" | sed 's/^/  /')"
  icb_log "coverage: all $(printf '%s\n' "$need" | sed '/^$/d' | wc -l | tr -d ' ') cuda*/cublas* symbols libggml-cuda.a needs are defined by the shim"
fi

if [ "$ICB_DRY" = 1 ]; then tmp='<mktemp beside --out>'; else
  mkdir -p "$(dirname "$out")"
  tmp=$(mktemp "$out.tmp.XXXXXX")
  trap 'rm -f -- "$tmp"' EXIT   # set before the link, so a failed link leaves nothing behind
fi
python3 -I - "$linktxt" "$tmp" "$sysroot" "$ICB_DRY" "${ICUDA_ALLOW_DYLIB:-0}" "$lb/$tdir" "${extra[@]}" <<'PY'
import os, shlex, subprocess, sys
linktxt, out, sysroot, dry, allow_dylib, cwd, *extra = sys.argv[1:]
if dry == "1" and not os.path.exists(linktxt):
    print(f"+ (cd {shlex.quote(cwd)} && <argv of {linktxt}> with -isysroot {sysroot} after argv[0], -o {out}, "
          f"and before libggml.a: {shlex.join(extra)})")
    sys.exit(0)
lines = [l for l in open(linktxt).read().splitlines() if l.strip()]
if len(lines) != 1:
    sys.exit(f"link-llama: {linktxt} has {len(lines)} commands; expected one")
argv = shlex.split(lines[0])
for t in argv:
    if t in ("&&", "||", ";", "|", ">", "<") or "$(" in t or "`" in t:
        sys.exit(f"link-llama: {linktxt} is not a plain command (token {t!r})")
if argv.count("-o") != 1:
    sys.exit("link-llama: the link line does not have exactly one -o")
argv[argv.index("-o") + 1] = out
idx = [i for i, t in enumerate(argv) if os.path.basename(t) == "libggml.a"]
if len(idx) != 1:
    sys.exit(f"link-llama: {len(idx)} libggml.a operands in the link line; expected 1")
argv = argv[: idx[0]] + extra + argv[idx[0]:]
if "-isysroot" not in argv:
    argv = argv[:1] + ["-isysroot", sysroot] + argv[1:]
dylibs = [t for t in argv if t.endswith(".dylib") and not t.startswith(("/usr/lib/", "/System/"))]
if dylibs and allow_dylib != "1":
    sys.exit("link-llama: the link line names non-system dylibs (not relocatable; configure with LLAMA_OPENSSL=OFF, "
             "or ICUDA_ALLOW_DYLIB=1):\n  " + "\n  ".join(dylibs))
print(f"+ (cd {shlex.quote(cwd)} && {shlex.join(argv)})", file=sys.stderr)
if dry == "1":
    sys.exit(0)
sys.exit(subprocess.run(argv, cwd=cwd).returncode)
PY
[ "$ICB_DRY" = 1 ] && exit 0
[ -s "$tmp" ] || icb_die "the linker wrote nothing to $tmp"
bad=$(otool -L "$tmp" | tail -n +2 | awk '{print $1}' | grep -vE '^(/usr/lib/|/System/)' || true)
if [ -n "$bad" ]; then
  [ "${ICUDA_ALLOW_DYLIB:-0}" = 1 ] || icb_die "$target links non-system dylibs (not relocatable):
$(printf '%s\n' "$bad" | sed 's/^/  /')"
  icb_log "WARNING: $target links non-system dylibs (ICUDA_ALLOW_DYLIB=1): $bad"
fi
mv -f "$tmp" "$out"; trap - EXIT
icb_log "linked $out ($(stat -f%z "$out") bytes)"
