#!/bin/bash
# The read-only measurement of icudad's cost against a TinyGPU server: robench run directly on the server's socket
# and through icudad --readonly, in alternating blocks. Reads only (robench and icudad --readonly each refuse
# anything else); the server takes one client at a time, so icudad is started before each proxied block and stopped
# after it, and the direct client gets the server to itself.
#
#   usage: ICUDAD_REAL_READONLY_OK=1 bench/real-readonly.sh SERVER_SOCK ICUDAD_SOCK [R [N [K]]]
#     SERVER_SOCK  the TinyGPU server's socket (the real one needs ICUDAD_REAL_READONLY_OK=1, or both tools refuse it)
#     ICUDAD_SOCK  where icudad listens for the proxied blocks; never the server's socket
#     R            rounds (default 3); each round is one direct and one proxied block, the order swapped every round
#     N, K         robench's sync ops per kind (default 3000) and reads per pipelined batch (default 16)
#   env: ICUDA_BUILD (default: build/ next to this script's directory), RO_SERVER_PGREP (default "TinyGPU server":
#        the pgrep -f pattern of the server process, whose pid must not change)
#
# Stops at once, with icudad stopped, on: robench exit 3 (bus master on) or 4 (PCI_COMMAND changed), any other
# robench failure, icudad not coming up, or the server's pid changing (or vanishing). Exit 0 only when every block
# ran to the end.
set -u

die() { echo "real-readonly: $*" >&2; exit 1; }
[ $# -ge 2 ] && [ $# -le 5 ] || die "usage: ICUDAD_REAL_READONLY_OK=1 $0 SERVER_SOCK ICUDAD_SOCK [R [N [K]]]"
SERVER=$1
PROXY=$2
R=${3:-3}
N=${4:-3000}
K=${5:-16}
B=${ICUDA_BUILD:-$(cd "$(dirname "$0")/.." && pwd)/build}
PAT=${RO_SERVER_PGREP:-TinyGPU server}
[ "$SERVER" != "$PROXY" ] || die "the icudad socket must not be the server's socket"
for x in robench icudad; do [ -x "$B/$x" ] || die "$B/$x is missing (make first)"; done
case "$R$N$K" in *[!0-9]*) die "R, N and K must be numbers";; esac

OUT=$(mktemp -d /tmp/icuda-ro.XXXXXX) || die "mktemp"
ICUDAD_PID=
stop_icudad() {
  if [ -n "$ICUDAD_PID" ]; then
    kill -TERM "$ICUDAD_PID" 2>/dev/null
    wait "$ICUDAD_PID" 2>/dev/null
    ICUDAD_PID=
  fi
}
server_pids() { pgrep -f "$PAT" | sort -n | tr '\n' ' '; }
PIDS0=
RECORDED=
# the "after" record and the pid compare, on every way out: a normal end, an abort, an interrupt
after_record() {
  local now
  RECORDED=1
  now=$(server_pids)
  echo "server_pid_after=$now"
  echo "load_after=$(uptime)"
  [ "$now" = "$PIDS0" ] || { echo "real-readonly: SERVER PID CHANGED: \"$PIDS0\" before, \"$now\" after" >&2; return 1; }
}
on_exit() {
  local rc=$?
  stop_icudad
  if [ -n "$PIDS0" ] && [ -z "$RECORDED" ]; then after_record || rc=1; fi
  exit $rc
}
trap on_exit EXIT
trap 'exit 130' INT TERM

PIDS0=$(server_pids)
[ -n "$PIDS0" ] || die "no process matches \"$PAT\": is the server running?"
LOAD0=$(uptime)
echo "real-readonly: server $SERVER, icudad $PROXY, R=$R N=$N K=$K, results in $OUT"
echo "server_pid_before=$PIDS0"
echo "load_before=$LOAD0"

check_pid() {
  local now
  now=$(server_pids)
  [ "$now" = "$PIDS0" ] || die "SERVER PID CHANGED after $1: \"$PIDS0\" before, \"$now\" now; stopping"
}

# run robench on $2 into $OUT/$1.txt; stop the whole run on any failure
bench() {
  local name=$1 sock=$2 rc
  "$B/robench" "$sock" "$N" "$K" >"$OUT/$name.txt" 2>"$OUT/$name.err"
  rc=$?
  sed "s/^/$name: /" "$OUT/$name.txt"
  case $rc in
  0) ;;
  3) cat "$OUT/$name.err" >&2; stop_icudad; die "ABORT in $name: BUS MASTER IS ON (robench exit 3); nothing else was sent" ;;
  4) cat "$OUT/$name.err" >&2; stop_icudad; die "ABORT in $name: PCI_COMMAND CHANGED during the block (robench exit 4)" ;;
  *) cat "$OUT/$name.err" >&2; stop_icudad; die "ABORT in $name: robench exit $rc" ;;
  esac
}

direct() { bench "direct-$1" "$SERVER"; check_pid "direct-$1"; }
proxied() {
  local log="$OUT/icudad-$1.log" i
  "$B/icudad" --readonly --listen "$PROXY" --upstream "$SERVER" 2>"$log" &
  ICUDAD_PID=$!
  for i in $(seq 1 300); do
    grep -q "icudad: listening on" "$log" 2>/dev/null && break
    kill -0 "$ICUDAD_PID" 2>/dev/null || { cat "$log" >&2; ICUDAD_PID=; die "icudad exited before listening (block proxied-$1)"; }
    sleep 0.01
  done
  grep -q "icudad: listening on" "$log" || { cat "$log" >&2; stop_icudad; die "icudad did not come up (block proxied-$1)"; }
  bench "proxied-$1" "$PROXY"
  stop_icudad
  check_pid "proxied-$1"
}

for r in $(seq 1 "$R"); do
  if [ $((r % 2)) = 1 ]; then direct "$r"; proxied "$r"; else proxied "$r"; direct "$r"; fi
done

after_record || exit 1

# the summary: per op, the median over the R blocks of each block's p50 and p99
echo
echo "summary: median over $R blocks of each block's p50 / p99, in us (N=$N per block, K=$K)"
grep -h '^chip_id=\|^vendor_device=\|^pci_command_' "$OUT"/direct-*.txt "$OUT"/proxied-*.txt | sort | uniq -c | sed 's/^ */  /'
echo
awk -v R="$R" '
  function med(key,   n, i, j, t, a) {
    n = 0; for (i = 1; i <= R; i++) if ((key, i) in v) a[++n] = v[key, i]
    if (!n) return ""
    for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (a[j] < a[i]) { t = a[i]; a[i] = a[j]; a[j] = t }
    return n % 2 ? a[(n + 1) / 2] : (a[n / 2] + a[n / 2 + 1]) / 2
  }
  FNR == 1 { nf = split(FILENAME, f, "/"); name = f[nf]; sub(/\.txt$/, "", name); path = name; sub(/-.*/, "", path); blk = name; sub(/.*-/, "", blk) }
  /^op=/ {
    op = ""; for (i = 1; i <= NF; i++) { split($i, kv, "="); val[kv[1]] = kv[2] }
    op = val["op"]; if (val["k"] != "") op = op " (k=" val["k"] ")"
    if (!(op in seen)) { seen[op] = 1; order[++nops] = op }
    v[path SUBSEP op SUBSEP "p50", blk] = val["p50_us"]; v[path SUBSEP op SUBSEP "p99", blk] = val["p99_us"]
    delete val
  }
  END {
    printf "| op | direct p50 | direct p99 | proxied p50 | proxied p99 | added p50 | added p99 |\n"
    printf "|---|---:|---:|---:|---:|---:|---:|\n"
    for (o = 1; o <= nops; o++) {
      op = order[o]
      d50 = med("direct" SUBSEP op SUBSEP "p50"); d99 = med("direct" SUBSEP op SUBSEP "p99")
      p50 = med("proxied" SUBSEP op SUBSEP "p50"); p99 = med("proxied" SUBSEP op SUBSEP "p99")
      if (d50 == "" || p50 == "") { printf "| %s | %s | %s | %s | %s | n/a | n/a |\n", op, d50, d99, p50, p99; continue }
      printf "| %s | %.2f | %.2f | %.2f | %.2f | %+.2f us (%+.0f%%) | %+.2f us (%+.0f%%) |\n", op, d50, d99, p50, p99,
             p50 - d50, (d50 > 0 ? 100 * (p50 - d50) / d50 : 0), p99 - d99, (d99 > 0 ? 100 * (p99 - d99) / d99 : 0)
    }
  }' "$OUT"/direct-*.txt "$OUT"/proxied-*.txt || die "the summary failed"
echo
echo "real-readonly: done, all $((2 * R)) blocks ran to the end; raw output in $OUT"
