#!/bin/bash
# Writes icudad's LaunchAgent and copies its three binaries. It NEVER loads anything: no launchctl call of any kind.
# Loading is the human's step, printed at the end (launchd/README.md).
#
#   launchd/install.sh --i-understand-this-writes-a-launch-agent --prefix DIR
#                      [--agents-dir DIR] [--listen PATH] [--log PATH] [--build DIR] [--label NAME] [--own-server] [--enable-cold-helper]
#
#   --prefix DIR      the binaries go to DIR/libexec/icuda/ (icudad, icuda-supervise, icuda-bmclear); absolute
#   --agents-dir DIR  where the plist goes (default ~/Library/LaunchAgents); absolute
#   --listen PATH     icudad's socket for drivers (default ~/Library/Application Support/icuda/icudad.sock)
#   --log PATH        the job's stdout and stderr (default ~/Library/Logs/icuda/icudad.log)
#   --build DIR       where make put the binaries (default build/ in this tree)
#   --label NAME      the job's label (default local.icuda.icudad)
#   --enable-cold-helper  install and enable icuda-cold (default off; requires card validation by the owner)
#
# Refuses (exit 2), writing nothing: without the long flag above; a relative or missing prefix; a plist already there
# (it may be loaded: unload it first, then remove it); binaries missing; a listen path that does not fit a unix socket
# address or that is the TinyGPU server's own socket. Exit 0 when everything is written and the plist passes plutil.
set -u
die() { echo "install: $*" >&2; exit 2; }
HERE=$(cd "$(dirname "$0")/.." && pwd)
OK=0 OWN_SERVER=0 PREFIX= AGENTS="$HOME/Library/LaunchAgents" LISTEN="$HOME/Library/Application Support/icuda/icudad.sock"
LOG="$HOME/Library/Logs/icuda/icudad.log" BUILD="$HERE/build" LABEL=local.icuda.icudad
COLD=0
while [ $# -gt 0 ]; do
  case $1 in
  --i-understand-this-writes-a-launch-agent) OK=1 ;;
  --own-server) OWN_SERVER=1 ;;
  --prefix) PREFIX=${2-}; shift ;;
  --agents-dir) AGENTS=${2-}; shift ;;
  --listen) LISTEN=${2-}; shift ;;
  --log) LOG=${2-}; shift ;;
  --build) BUILD=${2-}; shift ;;
  --label) LABEL=${2-}; shift ;;
  --enable-cold-helper) COLD=1 ;;
  *) die "unknown argument $1 (see the header of $0)" ;;
  esac
  shift
done
[ "$OK" = 1 ] || die "refusing: this writes a LaunchAgent and copies binaries; pass --i-understand-this-writes-a-launch-agent (it still loads nothing)"
case $PREFIX in /*) ;; *) die "--prefix must be an absolute path (got '${PREFIX}')" ;; esac
case $AGENTS in /*) ;; *) die "--agents-dir must be an absolute path (got '$AGENTS')" ;; esac
case $LISTEN in /*) ;; *) die "--listen must be an absolute path (got '$LISTEN')" ;; esac
case $LOG in /*) ;; *) die "--log must be an absolute path (got '$LOG')" ;; esac
case $LABEL in *[!A-Za-z0-9._-]*|'') die "--label: letters, digits, '.', '_' and '-' only (got '$LABEL')" ;; esac
for v in "$PREFIX" "$AGENTS" "$LISTEN" "$LOG"; do
  case $v in *'&'*|*'<'*|*'>'*|*'@'*|*'|'*|*\\*) die "refusing a path with &, <, >, @, | or backslash in it: '$v'" ;; esac
done
[ "${#LISTEN}" -le 103 ] || die "--listen is ${#LISTEN} bytes; a unix socket address holds 103"
REAL_TMP=$(getconf DARWIN_USER_TEMP_DIR 2>/dev/null || true)
[ -n "$REAL_TMP" ] && [ "${LISTEN%/*}/" = "${REAL_TMP%/}/" ] && [ "${LISTEN##*/}" = tinygpu.sock ] && die "--listen is the TinyGPU server's own socket"
for x in icudad icuda-supervise icuda-bmclear; do [ -x "$BUILD/$x" ] || die "$BUILD/$x is missing (run make first)"; done
[ "$COLD" = 0 ] || [ -x "$BUILD/icuda-cold" ] || die "$BUILD/icuda-cold is missing (run make first)"
PLIST=$AGENTS/$LABEL.plist
[ ! -e "$PLIST" ] || die "$PLIST exists already (it may be loaded): launchctl bootout gui/$(id -u)/$LABEL, remove it, then run this again"
DEST=$PREFIX/libexec/icuda

# Only a directory we create for the socket may have its mode changed. mkdir without -p tells us who created it.
LISTEN_DIR=$(dirname "$LISTEN")
mkdir -p "$(dirname "$LISTEN_DIR")" || die "cannot create the socket parent"
if mkdir "$LISTEN_DIR" 2>/dev/null; then
  chmod 700 "$LISTEN_DIR" || die "cannot protect $LISTEN_DIR"
elif [ ! -d "$LISTEN_DIR" ]; then
  die "cannot create $LISTEN_DIR"
fi
mkdir -p "$DEST" "$AGENTS" "$(dirname "$LOG")" || die "cannot create the directories"
for x in icudad icuda-supervise icuda-bmclear; do install -m 0755 "$BUILD/$x" "$DEST/$x" || die "cannot copy $x to $DEST"; done
GRACE=100 EXITTIMEOUT=150 COLDARGS= COPIED='icudad, icuda-supervise, icuda-bmclear'
if [ "$COLD" = 1 ]; then
  install -m 0755 "$BUILD/icuda-cold" "$DEST/icuda-cold" || die "cannot copy icuda-cold to $DEST"
  COLDARGS="<string>--cold-helper</string><string>$DEST/icuda-cold</string>"
  COPIED="$COPIED, icuda-cold"
  GRACE=240 EXITTIMEOUT=300
fi
TMP=$(mktemp "$AGENTS/.$LABEL.XXXXXX") || die "mktemp in $AGENTS"
SERVERARGS=
if [ "$OWN_SERVER" = 1 ]; then
  if [ "$COLD" = 1 ]; then EXITTIMEOUT=305; else EXITTIMEOUT=165; fi
  SERVERARGS="<string>--server</string><string>/Applications/TinyGPU.app/Contents/MacOS/TinyGPU</string><string>--snapshot-dir</string><string>$(dirname "$LOG")</string>"
fi
sed -e "s|@LABEL@|$LABEL|g" -e "s|@SUPERVISE@|$DEST/icuda-supervise|g" -e "s|@BMCLEAR@|$DEST/icuda-bmclear|g" \
    -e "s|@ICUDAD@|$DEST/icudad|g" -e "s|@LISTEN@|$LISTEN|g" -e "s|@LOG@|$LOG|g" \
    -e "s|@GRACE@|$GRACE|g" -e "s|@EXITTIMEOUT@|$EXITTIMEOUT|g" -e "s|@COLDARGS@|$COLDARGS|g" -e "s|@SERVERARGS@|$SERVERARGS|g" "$HERE/launchd/icudad.plist.in" > "$TMP" || { rm -f "$TMP"; die "sed"; }
if grep -q '@[A-Z]*@' "$TMP"; then rm -f "$TMP"; die "a placeholder was left in the plist"; fi
plutil -lint "$TMP" >/dev/null || { rm -f "$TMP"; die "the plist does not pass plutil -lint"; }
chmod 644 "$TMP" && mv "$TMP" "$PLIST" || die "cannot write $PLIST"
cat <<EOF
install: wrote $PLIST
install: copied $COPIED to $DEST
install: NOTHING WAS LOADED. To start it (with the owner present, the card in view, no other GPU process running):
  launchctl bootstrap gui/$(id -u) $(printf '%q' "$PLIST")
  launchctl print gui/$(id -u)/$LABEL | grep -E 'state|pid|last exit'
  tail -f $(printf '%q' "$LOG")
To stop it: launchctl bootout gui/$(id -u)/$LABEL   (SIGTERM to the supervisor, passed on to icudad; ExitTimeOut $EXITTIMEOUT s)
Drivers connect to: $LISTEN
EOF
