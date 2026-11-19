#!/bin/bash
# toolchain/cc-one.sh - compile one ggml-cuda translation unit through tinycc; prints "ok <base>" or "FAIL <base>".
# Origin: macuda cuda-shim/build/cc-one.sh @ 4dfe821. Audit E/F row "build/cc-one.sh": keep, fold into M16 (L22).
# Changes (L22): the include and macro lists no longer travel as unquoted strings ($INC $DEFS $FA, split on spaces):
# includes are built here from ICUDA_GGML_DIR as single quoted words, and the macros are read from ICUDA_DEFS_FILE,
# one per line, so a path with a space in it reaches tinycc intact.
# Usage: cc-one.sh <tu.cu>      (build-ggml-cuda.sh runs it through xargs; environment below is set there)
#   ICUDA_GGML_DIR  ICUDA_OBJ_DIR  ICUDA_LOG_DIR  ICUDA_DEFS_FILE  and everything tinycc reads
set -u
case "${1:-}" in
  -h|--help) sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
  '') echo "usage: $0 <tu.cu>" >&2; exit 2;;
esac
f=$1; b=$(basename "$f" .cu)
: "${ICUDA_GGML_DIR:?}" "${ICUDA_OBJ_DIR:?}" "${ICUDA_LOG_DIR:?}" "${ICUDA_DEFS_FILE:?}"
args=("$f" -o "$ICUDA_OBJ_DIR/$b.o" "-I$ICUDA_GGML_DIR/include" "-I$ICUDA_GGML_DIR/src" "-I$ICUDA_GGML_DIR/src/ggml-cuda")
while IFS= read -r d || [ -n "$d" ]; do [ -n "$d" ] && args+=("$d"); done < "$ICUDA_DEFS_FILE"
if "$(dirname "$0")/tinycc" "${args[@]}" > "$ICUDA_LOG_DIR/$b.log" 2>&1; then echo "ok $b"; else echo "FAIL $b"; fi
