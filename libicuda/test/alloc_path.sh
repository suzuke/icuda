#!/bin/bash


set -u
o=${1:?usage: alloc_path.sh <build>/obj/libicuda/src/drv/tinynv.o}
[ -f "$o" ] || { echo "alloc_path: no object $o"; exit 2; }
u=$(nm -u "$o" | awk '{print $NF}' | sed 's/^_//') || { echo "alloc_path: nm could not read $o"; exit 2; }
fail=0
if printf '%s\n' "$u" | grep -qx tinynv_mm_alloc_buffer; then
  echo "alloc_path: $o calls tinynv_mm_alloc_buffer: every device buffer tinynv.c hands out must come from tinynv_exec_alloc_zeroed, which zeroes it first"
  fail=1
fi
if ! printf '%s\n' "$u" | grep -qx tinynv_exec_alloc_zeroed; then
  echo "alloc_path: $o does not call tinynv_exec_alloc_zeroed: cudaMalloc's card path no longer goes through the zeroing allocation"
  fail=1
fi
[ "$fail" = 0 ] && echo "alloc_path: tinynv.c takes device memory only through tinynv_exec_alloc_zeroed"
exit "$fail"
