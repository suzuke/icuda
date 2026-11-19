#!/bin/bash
# Test gap 17 (handler_reachability, docs/audit/A-B-transport-teardown.md): everything reachable from a signal handler
# is on an async-signal-safe allowlist. Three checks on the handler's translation unit:
#   1. clang's call graph (the analyzer's debug.DumpCallGraph), walked from the handler: every reachable function that
#      the translation unit does not define (nm of an -O0 object, where nothing is inlined away) must be allowlisted;
#   2. no indirect branch in the code of the handler or of anything it reaches in the unit (the call graph cannot see
#      through a function pointer): no blr/br on arm64, no `call *` / `jmp *` on x86;
#   3. with --tu: nm -u of the optimised object (what the linker will resolve) is a subset of the allowlist, so the
#      whole unit holds only the handler's needs.
# usage: handler_reach.sh [--tu] SOURCE ROOT [CFLAGS...]
#   default: --tu libicuda/src/crash_handler.c icd_crash_handler
#   4. every write(2) in the unit has the constant 2 as its descriptor (the LLVM IR at -O1).
# Exit 0 when every check passes. Run on macuda's tinynv.c with ROOT quiesce_and_continue, it fails (the red run).
set -u
ALLOW="write poll _exit"
tu=0
if [ $# -eq 0 ]; then set -- --tu libicuda/src/crash_handler.c icd_crash_handler; fi
if [ "$1" = "--tu" ]; then tu=1; shift; fi
src=$1 root=$2
shift 2
cflags=(-std=c11 -D_DARWIN_C_SOURCE "$@")
work=$(mktemp -d "${TMPDIR:-/tmp}/handler_reach.XXXXXX") || exit 2
trap 'rm -rf "$work"' EXIT

if ! clang "${cflags[@]}" -fsyntax-only -Xclang -analyze -Xclang -analyzer-checker=debug.DumpCallGraph "$src" >"$work/cg" 2>&1; then
  echo "handler_reach: clang could not build the call graph of $src"; cat "$work/cg"; exit 2
fi
clang "${cflags[@]}" -O0 -c "$src" -o "$work/o0.o" 2>"$work/err0" || { echo "handler_reach: cannot compile $src"; cat "$work/err0"; exit 2; }
defined=$(nm --defined-only "$work/o0.o" | awk '$2 ~ /^[TtW]$/ {s=$3; sub(/^_/, "", s); print s}')

# the call graph: "Function: NAME calls: A B ..." -> breadth first from ROOT
reach=$(awk -v root="$root" '
  /Function: / { name=$2; for (i=4; i<=NF; i++) calls[name]=calls[name] " " $i; seen[name]=1 }
  END {
    if (!(root in seen)) { print "!MISSING"; exit }
    q[0]=root; head=0; tail=1; mark[root]=1
    while (head < tail) {
      f=q[head++]; print f
      n=split(calls[f], c, " ")
      for (i=1; i<=n; i++) if (!(c[i] in mark)) { mark[c[i]]=1; q[tail++]=c[i] }
    }
  }' "$work/cg")
if [ "$reach" = "!MISSING" ]; then echo "handler_reach: $root is not a function of $src"; exit 2; fi

fail=0
echo "handler_reach: functions reachable from $root in $src:"
for f in $reach; do
  if echo "$defined" | grep -qx -- "$f"; then echo "  $f (defined in the unit)"; continue; fi
  if echo " $ALLOW " | grep -q " $f "; then echo "  $f (allowlisted: async-signal-safe)"; continue; fi
  echo "  $f  <-- NOT on the async-signal-safe allowlist ($ALLOW)"; fail=1
done

# indirect branches in the unit's reachable, defined functions
for f in $reach; do
  echo "$defined" | grep -qx -- "$f" || continue
  dis=$(objdump -d --no-show-raw-insn --disassemble-symbols="_$f" "$work/o0.o" 2>/dev/null || objdump -d --no-show-raw-insn --disassemble-symbols="$f" "$work/o0.o" 2>/dev/null)
  if echo "$dis" | grep -Eq '^[[:space:]]*[0-9a-f]+:[[:space:]]+(blr|br|blraa|blrab|braa|brab)[[:space:]]|call[a-z]*[[:space:]]+\*|jmp[a-z]*[[:space:]]+\*'; then
    echo "  $f makes an indirect call or jump: the call graph cannot see where it goes"; fail=1
  fi
done

# every write(2) reachable in the unit writes to fd 2 and nothing else: in the LLVM IR at -O1, where the descriptor is
# a constant when it is one, each call of @write must pass i32 2 as its first argument (a variable or another
# number, write(3, ...) or write(fd, ...), fails). The unit is the handler's alone (check 3 below), so its calls are
# the handler's.
clang "${cflags[@]}" -O1 -S -emit-llvm -o "$work/o1.ll" "$src" 2>"$work/errll" || { echo "handler_reach: cannot emit IR for $src"; cat "$work/errll"; exit 2; }
# (on Darwin the callee is @"\01_write", the C name behind an asm label; elsewhere @write)
wcall='call [^@]*@("\\01_)?write"?\('
nwrite=$(grep -cE "$wcall" "$work/o1.ll")
bad=$(grep -E "$wcall" "$work/o1.ll" | grep -vE '@("\\01_)?write"?\(i32( noundef)? 2,')
echo "handler_reach: $nwrite call(s) of write in the IR, every one to fd 2 unless listed below"
if [ "$nwrite" = 0 ] && grep -qx write <<<"$reach"; then echo "  the call graph reaches write but no call of it was found in the IR: the pattern is stale"; fail=1; fi
if [ -n "$bad" ]; then echo "$bad" | sed 's/^/  NOT fd 2: /'; fail=1; fi

if [ $tu = 1 ]; then
  clang "${cflags[@]}" -O2 -c "$src" -o "$work/o2.o" 2>"$work/err2" || { echo "handler_reach: cannot compile $src at -O2"; cat "$work/err2"; exit 2; }
  und=$(nm -u "$work/o2.o" | sed 's/^_//')
  echo "handler_reach: undefined symbols of the -O2 object: $(echo $und)"
  for s in $und; do
    echo " $ALLOW " | grep -q " $s " || { echo "  $s  <-- the unit needs more than the allowlist"; fail=1; }
  done
fi
if [ $fail = 0 ]; then echo "handler_reach: PASS (allowlist: $ALLOW)"; else echo "handler_reach: FAIL"; fi
exit $fail
