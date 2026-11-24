#!/bin/bash


# Origin: macuda cuda-shim/build/link-null.sh @ 4dfe821.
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

extra=("$REG" "$GA" "$RT" "$BL" "$DRV" "$DEM")
if [ "$ICB_DRY" = 1 ]; then
  sysroot='<sdk.sh>'
else
  sysroot=${ICUDA_SYSROOT:-$(bash "$ICB_DIR/sdk.sh")}
  [ -f "$linktxt" ] || icb_die "no link line at $linktxt (build the target in the CPU-only tree first: toolchain/llama.sh)"
  for f in "${extra[@]}"; do [ -f "$f" ] || icb_die "missing link input $f"; done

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
