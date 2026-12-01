#!/bin/sh

# Origin: macuda tools/preflight.sh @ 4dfe821.
R=$(cd "$(dirname "$0")/.." && pwd)
STATE_DIR=${ICUDA_STATE_DIR:-$HOME/Library/Application Support/icuda}
DART_STALE=${DART_STALE:-$STATE_DIR/dart-stale}
DEXT_SEEN=${DEXT_SEEN:-$(dirname "$DART_STALE")/dext-seen}


abort=0; why=""
fail() { abort=1; why="${why:+$why; }$1"; }


dart_verdict() { if [ "$1" = 1 ]; then [ "$2" = 1 ] && [ "$3" = 1 ] && echo stale || echo new-fault; else [ "$2" = 1 ] && echo reenum || echo clean; fi; }


dext_verdict() { if [ "$1" = 0 ]; then echo first; elif [ "$2" -gt "$1" ]; then echo newer; else echo same; fi; }


boot_verdict() { if [ "$1" = 0 ]; then echo unknown; elif [ $(( $1 > $2 ? $1 - $2 : $2 - $1 )) -gt 60 ]; then echo rebooted; else echo same-boot; fi; }
dextcount_verdict() { if [ "$1" -ge 5 ]; then echo refuse; elif [ "$1" -ge 2 ]; then echo warn; else echo ok; fi; }
if [ "${1:-}" = --selftest ]; then
  ok=1; chk() { r=$(dart_verdict $1 $2 $3); [ "$r" = "$4" ] || { echo "SELFTEST FAIL: dart_verdict $1 $2 $3 = $r, expected $4"; ok=0; }; }
  chk 1 1 1 stale; chk 1 1 0 new-fault; chk 1 0 0 new-fault; chk 1 0 1 new-fault; chk 0 1 0 reenum; chk 0 1 1 reenum; chk 0 0 0 clean; chk 0 0 1 clean
  chd() { r=$(dext_verdict $1 $2); [ "$r" = "$3" ] || { echo "SELFTEST FAIL: dext_verdict $1 $2 = $r, expected $3"; ok=0; }; }
  chd 0 1000 first; chd 1000 1000 same; chd 1000 999 same; chd 1000 1001 newer
  chb() { r=$(boot_verdict $1 $2); [ "$r" = "$3" ] || { echo "SELFTEST FAIL: boot_verdict $1 $2 = $r, expected $3"; ok=0; }; }
  chb 0 1763500000 unknown; chb 1763400000 1763500000 rebooted; chb 1763500000 1763500000 same-boot
  chb 1795014798 1795014797 same-boot; chb 1763500000 1763500060 same-boot; chb 1763500060 1763500000 same-boot; chb 1763500000 1763500061 rebooted
  chn() { r=$(dextcount_verdict $1); [ "$r" = "$2" ] || { echo "SELFTEST FAIL: dextcount_verdict $1 = $r, expected $2"; ok=0; }; }
  chn 0 ok; chn 1 ok; chn 2 warn; chn 4 warn; chn 5 refuse; chn 9 refuse
  [ $ok = 1 ] && { echo "preflight --selftest: dart_verdict OK on all 8 combinations (absent+snapshot REFUSES); dext_verdict OK on 4 (a newer instance REFUSES); boot_verdict OK on 7 (wording only; kern.boottime within 60 s is the same boot); dextcount_verdict OK on 6 (5 or more REFUSES)"; exit 0; } || exit 1
fi
echo "== $(date '+%F %T')  preflight =="


pci=$(system_profiler SPPCIDataType 2>/dev/null)

ioreg_pci=$(ioreg -a -r -c IOPCIDevice)
gpu=$(printf '%s' "$ioreg_pci" | python3 "$R/tools/pci-preflight.py")

DEVID=$(echo "$gpu" | cut -d' ' -f1); LWIDTH=$(echo "$gpu" | cut -d' ' -f2)
LSPEED=$(echo "$gpu" | cut -d' ' -f3-4); LSTATE=$(echo "$gpu" | cut -d' ' -f5)
[ -n "$LWIDTH" ] || LWIDTH=?; [ -n "$LSTATE" ] || LSTATE=down
echo "-- Thunderbolt --"
system_profiler SPThunderboltDataType 2>/dev/null | awk '/Vendor Name: (Apple|$)/{next} /Device Name|Vendor Name/{print "   "$0}' | grep -v "MacBook\|iMac\|Mac " | head -4
echo "-- PCI --"
if [ -z "$DEVID" ]; then echo "   no NVIDIA display function on the PCI bus"; fail "no NVIDIA GPU on the bus"
else
  echo "   NVIDIA $DEVID, link $LSTATE, $LWIDTH at $LSPEED"
  [ "$LSTATE" = up ] || { echo "   $DEVID link NOT up"; fail "PCI link not up"; }
  [ -z "${EGPU_GPU_DEVID:-}" ] || [ "$EGPU_GPU_DEVID" = "$DEVID" ] || \
    { echo "   expected EGPU_GPU_DEVID=$EGPU_GPU_DEVID but found $DEVID"; fail "unexpected GPU $DEVID"; }
fi
echo "-- IOKit nub --"


nub=$(printf '%s' "$ioreg_pci" | python3 "$R/tools/pci-preflight.py" --nub)

echo "$nub" | grep -E 'IOPCIResourced|IODEXTMatchCount' | sed 's/^ *[| ]*/   /'
echo "$nub" | grep -q '"IOPCIResourced" = Yes' || { echo "   IOPCIResourced missing"; fail "IOPCIResourced missing"; }


SNAP=$DART_STALE
present=0; matches=0; snapshot=0; [ -f "$SNAP" ] && snapshot=1


dart_all=$(ioreg -l -w0 2>/dev/null | grep -o '"pci-dart-error-data" = <[0-9a-f]*>' | head -1)
if [ -n "$dart_all" ]; then
  present=1; cur=$dart_all


  # Found in the macuda tree 2026-09-17 (A had already fixed it in the EGPU tree; this is that fix, keeping this tree's
  # portable SNAP resolution).
  [ $snapshot = 1 ] && [ "$(tail -n 1 "$SNAP")" = "$cur" ] && matches=1
fi
case $(dart_verdict $present $snapshot $matches) in
  stale)     echo "   DART error data present, byte-identical to the snapshot: stale, not a new fault"
             sed -n 's/^why=/   reason: /p; s/^when=/   recorded: /p' "$SNAP" ;;
  new-fault) echo "   DART ERROR DATA PRESENT"; fail "new DART error data" ;;
  reenum)    echo "   DART error data ABSENT but a snapshot exists ($(sed -n 's/^when=//p' "$SNAP")): the nub has been RE-ENUMERATED since"
             echo "   it was taken. That is not a clean card, it is a changed one. A human looks first; then tools/dart-stale.sh --clear."
             fail "nub re-enumerated since the DART snapshot" ;;
  clean)     echo "   DART error data absent, no snapshot: clean" ;;
esac
dext_n=0; dext_newest=0; dext_pid=0


for dp in $(pgrep -f '^/Library/SystemExtensions/[^ ]*/org\.tinygrad\.tinygpu\.driver2' 2>/dev/null); do
  dext_n=$((dext_n+1)); ls_=$(ps -p "$dp" -o lstart= 2>/dev/null | sed 's/^ *//'); [ -n "$ls_" ] || continue
  ep=$(date -j -f "%a %b %d %H:%M:%S %Y" "$ls_" +%s 2>/dev/null || echo 0)
  [ "$ep" -gt "$dext_newest" ] && { dext_newest=$ep; dext_pid=$dp; }
done
rec=0; [ -f "$DEXT_SEEN" ] && rec=$(sed -n 's/^newest=//p' "$DEXT_SEEN" | head -1); rec=${rec:-0}
boot_now=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*sec = \([0-9]*\),.*/\1/p'); boot_now=${boot_now:-0}
rec_boot=0; [ -f "$DEXT_SEEN" ] && rec_boot=$(sed -n 's/^boot=//p' "$DEXT_SEEN" | head -1); rec_boot=${rec_boot:-0}
case $(dext_verdict "$rec" "$dext_newest") in
  first) if [ -f "$DEXT_SEEN" ]; then echo "   no usable dext instance in $DEXT_SEEN; first sighting will be recorded. Inspect this preflight with the card present before proceeding."
         else echo "   no dext record exists at $DEXT_SEEN; first sighting will be recorded. Inspect this preflight with the card present before proceeding."; fi
         if mkdir -p "$(dirname "$DEXT_SEEN")" &&
            printf 'newest=%s\npid=%s\ncount=%s\nwhen=%s\nboot=%s\n' "$dext_newest" "$dext_pid" "$dext_n" "$(date -Iseconds)" "$boot_now" > "$DEXT_SEEN"; then
           echo "   dext instances: $dext_n, newest pid $dext_pid started $(date -r "$dext_newest" '+%F %T') - recorded (first sighting)"
         else
           echo "   cannot record dext instance at $DEXT_SEEN; inspect the state directory permissions"
           fail "cannot record dext instance"
         fi ;;
  same)  echo "   dext instances: $dext_n, newest pid $dext_pid started $(date -r "$dext_newest" '+%F %T') - unchanged since the record" ;;
  newer) echo "   dext instances: $dext_n, NEWEST pid $dext_pid started $(date -r "$dext_newest" '+%F %T') is NEWER than the record ($(date -r "$rec" '+%F %T')):"
         case $(boot_verdict "$rec_boot" "$boot_now") in
           rebooted)  echo "   the MACHINE HAS REBOOTED since the record (recorded in the boot of $(date -r "$rec_boot" '+%F %T'), this boot $(date -r "$boot_now" '+%F %T'))."
                      echo "   Every reboot starts a new dext instance, so this is NOT by itself evidence that the card re-enumerated."
                      echo "   Still a changed machine: a human looks first (why did it reboot?); then tools/dart-stale.sh --clear."
                      fail "a new dext instance since the record (machine rebooted since; not by itself a re-enumeration)" ;;
           same-boot) echo "   same boot as the record ($(date -r "$boot_now" '+%F %T')), so the card has been RE-ENUMERATED since the last clean step."
                      echo "   A human looks first; then tools/dart-stale.sh --clear."
                      fail "a new dext instance since the record (same boot: the card re-enumerated)" ;;
           *)         echo "   the record carries no boot time (written before preflight kept one), so a reboot and a re-enumeration cannot be"
                      echo "   told apart here. Either way a human looks first; then tools/dart-stale.sh --clear."
                      fail "a new dext instance since the record (reboot or re-enumeration: the record has no boot time)" ;;
         esac ;;
esac
case $(dextcount_verdict "$dext_n") in
  warn)   echo "   WARNING: $((dext_n-1)) leftover dext instances in this boot (upstream reports a kernel panic after 8); reboot before replugging or power-cycling the enclosure again" ;;
  refuse) echo "   $dext_n dext instances in this boot: leaked instances never exit and upstream reports a kernel panic after 8."
          echo "   tools/dart-stale.sh --clear cannot clear it; only a reboot of the Mac does."
          fail "$dext_n dext instances in this boot: reboot the Mac before any GPU step or replug (dart-stale.sh --clear cannot clear it)" ;;
esac
echo "-- dext / server processes --"
for p in $(pgrep -f "tinygpu.driver2|org.tinygrad.tinygpu"); do ps -p $p -o pid,state,%cpu,time,command | tail -1 | cut -c1-100 | sed 's/^/   /'; done
ps -axo pid,state,%cpu,time,command | grep -E "TinyGPU( |$)|TinyGPU server" | grep -v grep | cut -c1-100 | sed 's/^/   /'


stuck() { ps -axo state,%cpu,command | grep -E "tinygpu|TinyGPU" | grep -v grep | awk '$1 ~ /U/ || $2+0 > 90 {print "   " $0}'; }
s1=$(stuck)
if [ -n "$s1" ]; then
  sleep 2; s2=$(stuck)
  if [ -n "$s2" ]; then echo "$s2" | sed 's/^   /   WEDGED (still, after 2 s): /'; fail "dext or server wedged"
  else echo "$s1" | sed 's/^   /   busy for a moment, clear 2 s later: /'; fi
fi
echo "-- socket / lock --"; ls -la "$TMPDIR/tinygpu.sock" "$TMPDIR/nv_usb4.lock" 2>&1 | sed 's/^/   /' | cut -c1-90


echo "-- tinygrad pkill guard --"
if g=$(sh "$(dirname "$0")/tinygpu-sentinel.sh" check); then echo "   sentinel files present ($(echo "$g" | grep -c present:))"
else echo "$g" | grep -v '^   present:' | sed 's/^   /   WARNING: /'; fi
echo "-- power --"; pmset -g 2>/dev/null | grep -E "powermode|lowpowermode" | sed 's/^/   /'
[ $abort -eq 0 ] && echo "VERDICT: OK to proceed (one GPU step at a time)" || echo "VERDICT: ABORT - do not touch the GPU [$why]"
exit $abort
