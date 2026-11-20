#!/bin/bash
# Module C's fuzz targets (docs/audit/C-bringup.md, fuzz plan F1-F6, F9, F10), built and run by `make fuzz-c`.
#   usage: run.sh BUILD_DIR SECONDS TARGET...
# libFuzzer when the compiler in FUZZ_CC can link it (Homebrew LLVM; Apple's ld needs -ld_classic for its objects):
# every target runs for SECONDS, all in parallel, from synthetic seeds (seeds.c; no NVIDIA ROM or firmware is used),
# with ASan and UBSan and no recovery. Otherwise the same harnesses run under the plain compiler with ASan/UBSan through
# driver.c: the seeds, then a deterministic loop of FUZZ_LOOP_N (100000) mutated inputs.
# Each target's log is BUILD_DIR/logs/<target>.log, its new inputs BUILD_DIR/corpus/<target>, a failing input
# BUILD_DIR/crashes/<target>-*. Fails when any target fails.
set -u
fz=${1:?usage: run.sh BUILD_DIR SECONDS TARGET...}; secs=${2:?}; shift 2
here=$(cd "$(dirname "$0")" && pwd)
cc=${FUZZ_CC:-/opt/homebrew/opt/llvm/bin/clang}
inc=${DRV_INC:?DRV_INC is set by the Makefile}
san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
cflags="-O1 -g -std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror"
mkdir -p "$fz/bin" "$fz/logs" "$fz/crashes" || exit 2

mode=loop
if [ -x "$cc" ]; then
  printf 'int LLVMFuzzerTestOneInput(const unsigned char *d, unsigned long n) { (void)d; (void)n; return 0; }\n' > "$fz/probe.c"
  if "$cc" -fsanitize=fuzzer,address -Wl,-ld_classic "$fz/probe.c" -o "$fz/probe" >"$fz/logs/probe.log" 2>&1 &&
     "$fz/probe" -runs=1 >>"$fz/logs/probe.log" 2>&1; then mode=libfuzzer; fi
fi
if [ $mode = libfuzzer ]; then
  lcc=$cc; lib_flags="$cflags $san -fsanitize=fuzzer-no-link"; link="-fsanitize=fuzzer $san -Wl,-ld_classic"
else
  # driver.c calls LLVMFuzzerInitialize only where a harness defines it (fuzz_pt); Apple's linker refuses the weak
  # reference unresolved without -U, so before this every other target failed to link in this mode
  lcc=cc; lib_flags="$cflags $san"; link="$san"; [ "$(uname)" = Darwin ] && link="$link -Wl,-U,_LLVMFuzzerInitialize"
  echo "fuzz-c: libFuzzer is not usable with $cc ($(tail -1 "$fz/logs/probe.log" 2>/dev/null)); running seeds and ${FUZZ_LOOP_N:-100000} mutated inputs per target instead"
fi
echo "fuzz-c: mode $mode, compiler $lcc"
make -s B="$fz/lib" CC="$lcc" CFLAGS="$lib_flags" "$fz/lib/libicuda.a" >"$fz/logs/lib.log" 2>&1 || { echo "fuzz-c: building the instrumented library failed:"; tail -20 "$fz/logs/lib.log"; exit 1; }
# the linker warns that -ld_classic is deprecated; that is the only line it prints
$lcc $cflags $san $([ $mode = libfuzzer ] && echo -fsanitize=fuzzer-no-link) $inc "$here/seeds.c" "$fz/lib/libicuda.a" \
  $([ $mode = libfuzzer ] && echo -Wl,-ld_classic) -o "$fz/bin/seeds" 2>"$fz/logs/seeds-build.log" || { cat "$fz/logs/seeds-build.log"; exit 1; }
rm -rf "$fz/seeds" && "$fz/bin/seeds" "$fz/seeds" || exit 1

for t in "$@"; do
  extra=""; [ $mode = loop ] && extra="$here/driver.c"
  $lcc $cflags $inc "$here/$t.c" $extra "$fz/lib/libicuda.a" $link -o "$fz/bin/$t" 2>"$fz/logs/$t-build.log" ||
    { echo "fuzz-c: building $t failed:"; cat "$fz/logs/$t-build.log"; exit 1; }
done

pids=() names=()
for t in "$@"; do
  mkdir -p "$fz/corpus/$t"
  if [ $mode = libfuzzer ]; then
    "$fz/bin/$t" -max_total_time="$secs" -timeout=10 -rss_limit_mb=4096 -malloc_limit_mb=2048 -print_final_stats=1 \
      -close_fd_mask=3 -artifact_prefix="$fz/crashes/$t-" "$fz/corpus/$t" "$fz/seeds/$t" >"$fz/logs/$t.log" 2>&1 &
  else
    "$fz/bin/$t" "$fz/seeds/$t" "${FUZZ_LOOP_N:-100000}" >"$fz/logs/$t.log" 2>&1 &
  fi
  pids+=($!) names+=("$t")
done
nfail=0
for i in "${!pids[@]}"; do
  t=${names[$i]}
  if wait "${pids[$i]}"; then
    runs=$(grep -o 'stat::number_of_executed_units: *[0-9]*' "$fz/logs/$t.log" | grep -o '[0-9]*$')
    [ $mode = loop ] && runs=$(tail -1 "$fz/logs/$t.log")
    echo "fuzz-c: pass $t: ${runs:-?} inputs in ${secs} s"
  else
    nfail=$((nfail + 1))
    echo "fuzz-c: FAIL $t (log $fz/logs/$t.log, inputs $fz/crashes/$t-*):"
    grep -E 'ERROR|runtime error|SUMMARY|deadly signal|timeout|Test unit written' "$fz/logs/$t.log" | head -8 | sed 's/^/    /'
  fi
done
echo "fuzz-c: ${#names[@]} targets, $nfail failed"
[ $nfail -eq 0 ]
