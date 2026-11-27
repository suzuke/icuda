#!/bin/bash


set -u
B=$(cd "${1:?usage: $0 BUILD_DIR}" && pwd)
HERE=$(cd "$(dirname "$0")/.." && pwd)
INST=$HERE/launchd/install.sh
D=$(mktemp -d /tmp/icuda-install.XXXXXX)
checks=0 fails=0
check() { checks=$((checks + 1)); if eval "$1"; then :; else fails=$((fails + 1)); echo "FAIL: $2"; fi; }
echo "test-install: working in $D"
mkdir -p "$D/home" "$D/stub"
cat > "$D/stub/launchctl" <<EOF
#!/bin/sh
echo "launchctl \$*" >> "$D/launchctl.calls"
exit 0
EOF
chmod +x "$D/stub/launchctl"
inst() { env HOME="$D/home" PATH="$D/stub:$PATH" bash "$INST" "$@" > "$D/out.txt" 2>&1; }
P=$D/prefix A=$D/agents L=$D/run/icudad.sock G=$D/logs/icudad.log
COMMON=(--prefix "$P" --agents-dir "$A" --listen "$L" --log "$G" --build "$B")

echo "1: refuses without the explicit flag, writing nothing"
inst "${COMMON[@]}"; rc=$?
check '[ $rc = 2 ] && grep -q "refusing: this writes a LaunchAgent" "$D/out.txt"' "exit 2 with the reason (got $rc)"
check '[ ! -e "$P" ] && [ ! -e "$A" ] && [ -z "$(ls -A "$D/home")" ]' "nothing created"

echo "2: refuses a relative prefix, an unknown argument, a listen path that is the server's socket name in the real temp dir"
inst --i-understand-this-writes-a-launch-agent --prefix rel --agents-dir "$A" --build "$B"; r1=$?
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --bogus; r2=$?
RT=$(getconf DARWIN_USER_TEMP_DIR)
inst --i-understand-this-writes-a-launch-agent --prefix "$P" --agents-dir "$A" --listen "${RT%/}/tinygpu.sock" --log "$G" --build "$B"; r3=$?
check '[ "$r1$r2$r3" = 222 ] && [ ! -e "$P" ] && [ ! -e "$A" ]' "all exit 2, nothing written ($r1$r2$r3)"

echo "3: with the flag, against the fake prefix: binaries copied, the plist written and valid, nothing loaded"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}"; rc=$?
PL=$A/local.icuda.icudad.plist
check '[ $rc = 0 ] && [ -f "$PL" ] && plutil -lint "$PL" >/dev/null' "exit 0, plist written and lint-clean (got $rc; $D/out.txt)"
check 'for x in icudad icuda-supervise icuda-bmclear; do [ -x "$P/libexec/icuda/$x" ] && cmp -s "$B/$x" "$P/libexec/icuda/$x" || exit 1; done' "the three binaries are in the prefix, identical to the build"
check '[ ! -e "$D/launchctl.calls" ]' "launchctl was never called"
check 'grep -q "NOTHING WAS LOADED" "$D/out.txt" && grep -q "launchctl bootstrap gui/" "$D/out.txt"' "it says nothing was loaded and prints the human's command"
check '[ -z "$(ls -A "$D/home")" ]' "nothing written under HOME"
x() { plutil -extract "$1" raw -o - "$PL" 2>/dev/null || true; }   # prints nothing for a missing key
xmiss() { ! plutil -extract "$1" raw -o - "$PL" >/dev/null 2>&1; }
check '[ "$(x Label)" = local.icuda.icudad ]' "Label"
check '[ "$(x ProgramArguments.0)" = "$P/libexec/icuda/icuda-supervise" ] && [ "$(x ProgramArguments.2)" = "$P/libexec/icuda/icuda-bmclear" ] && [ "$(x ProgramArguments.9)" = "$P/libexec/icuda/icudad" ]' \
  "the job is the supervisor, with the clear and icudad from the prefix"
check '[ "$(x ProgramArguments.3)" = --real ]' "the socket is --real (confstr's DARWIN_USER_TEMP_DIR, not a TMPDIR baked in)"
check '[ "$(x ProgramArguments.10)" = --card ] && [ "$(x ProgramArguments.11)" = --confirm-start ] && [ "$(x ProgramArguments.13)" = "$L" ]' "icudad --card --confirm-start --listen PATH"
check '[ "$(x ProgramArguments.14)" = --cold-helper ] && [ "$(x ProgramArguments.15)" = "$P/libexec/icuda/icuda-cold" ] && cmp -s "$B/icuda-cold" "$P/libexec/icuda/icuda-cold"' "the cold helper is on by default: copied, and an explicit icudad argument"
check '[ "$(x ProgramArguments.5)" = 240 ] && [ "$(x ExitTimeOut)" = 300 ]' "the default stop grace and launchd timeout cover the helper's bound"
check '! plutil -p "$PL" | grep -q -- "--upstream"' "no --upstream in the plist (the supervisor adds it)"
check '[ "$(x KeepAlive.SuccessfulExit)" = false ] && [ "$(x RunAtLoad)" = true ]' "KeepAlive SuccessfulExit=false, RunAtLoad"
check '[ "$(x LimitLoadToSessionType)" = Aqua ] && [ "$(x ProcessType)" = Interactive ]' "a GUI-session agent, Interactive"
check '[ "$(x EnvironmentVariables.ICUDAD_REAL_CARD_OK)" = 1 ] && [ "$(x EnvironmentVariables.ICUDA_BMCLEAR_REAL_OK)" = 1 ] && xmiss EnvironmentVariables.ICUDAD_REAL_READONLY_OK' \
  "the two opt-ins the job needs, and not the read-only one"
check '[ "$(x StandardErrorPath)" = "$G" ] && [ "$(x StandardInPath)" = /dev/null ]' "log path, stdin /dev/null"
check '! plutil -p "$PL" | grep -qE "EnableTransactions|EnablePressuredExit|AbandonProcessGroup"' \
  "no EnableTransactions (an idle job would get SIGKILL at once), no pressured exit, the group is not abandoned"

echo "4: the timing contract: icudad's worst stop < the stop grace; grace + the clear's hard bound < ExitTimeOut"
ETO=$(x ExitTimeOut)
GRACE=$(x ProgramArguments.5) CDL=$(x ProgramArguments.7)
check '[ "$(x ProgramArguments.4)" = --grace-s ] && [ "$(x ProgramArguments.6)" = --clear-deadline-ms ]' "the plist names the grace and the clear deadline"

HARD_MS=$(( CDL + 2 * 5000 + 3000 + 1500 ))

WORST=75
check '[ "$ETO" -ge 90 ]' "ExitTimeOut >= 90 (got $ETO)"
check '[ "$GRACE" -gt "$WORST" ]' "grace $GRACE s > icudad's worst stop $WORST s"
check '[ $(( GRACE * 1000 + HARD_MS )) -lt $(( ETO * 1000 )) ]' "grace + the clear's hard bound ($GRACE s + $HARD_MS ms) < ExitTimeOut ($ETO s)"
check 'grep -q "+ 2 \* call_ms + 999) / 1000 + 3" "$HERE/icudad/bmclear.c" && grep -q "g_clear_deadline_ms + 2 \* 5000 + 3000 + 1500" "$HERE/icudad/supervise.c"' \
  "the bounds this check assumes are still the ones in bmclear.c and supervise.c"

echo "5: refuses to overwrite a plist that is there (it may be loaded)"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}"; rc=$?
check '[ $rc = 2 ] && grep -q "exists already" "$D/out.txt"' "exit 2 (got $rc)"
check '[ ! -e "$D/launchctl.calls" ]' "still no launchctl call"

echo "6: the source has no launchctl invocation at all (only in the text it prints)"
check '! grep -vE "^[[:space:]]*#" "$INST" | grep -vE "^  launchctl|launchctl bootout gui|To stop it" | grep -q "launchctl"' "launchctl appears only in printed instructions"

echo "7: pre-existing socket parent permissions and sed-unsafe path"
mkdir -p "$D/keep"
chmod 755 "$D/keep"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --listen "$D/keep/icudad.sock" --label local.icuda.keep; rc=$?
check '[ $rc = 0 ] && [ "$(stat -f %Lp "$D/keep")" = 755 ]' "an existing socket parent keeps its mode (rc $rc)"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --prefix "$D/bad\\prefix" --agents-dir "$D/bad-agents"; rc=$?
check '[ $rc = 2 ] && [ ! -e "$D/bad-agents" ] && [ ! -e "$D/bad\\prefix" ]' "a backslash in a path is refused before writing (rc $rc)"

echo "8: server ownership is an explicit opt-in, with a stop budget covering the owned server"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --own-server --label local.icuda.own; rc=$?
PL=$A/local.icuda.own.plist
check '[ "$rc" = 0 ] && plutil -lint "$PL" >/dev/null' "the opt-in plist is written and valid"
check '[ "$(x ProgramArguments.8)" = --server ] && [ "$(x ProgramArguments.9)" = /Applications/TinyGPU.app/Contents/MacOS/TinyGPU ] && [ "$(x ProgramArguments.10)" = --snapshot-dir ] && [ "$(x ProgramArguments.11)" = "$D/logs" ]' "the opt-in names the server and snapshot directory"
check '[ "$(x ProgramArguments.12)" = -- ] && [ "$(x ProgramArguments.13)" = "$P/libexec/icuda/icudad" ]' "icudad remains the supervised child"
ETO=$(x ExitTimeOut)


OWN_EXTRA=$(( 2 * HARD_MS + 10000 + 2 * 2000 + 32000 + 4000 + 4000 + 7000 + 13000 + 10000 ))
check '[ $(( GRACE * 1000 + OWN_EXTRA )) -le $(( ETO * 1000 )) ]' "death during stop: grace, two clears, restart, scans, reaps and snapshots fit with margin"
check 'grep -q "#define OWNER_SERVER_STOP_MS 5000" "$HERE/icudad/server_owner.inc" && grep -q "#define OWNER_REAP_MS 2000" "$HERE/icudad/server_owner.inc" && grep -q "now_ms() + 11000" "$HERE/icudad/server_owner.inc"' "the checked server and snapshot budgets match the implementation"
check '[ ! -e "$D/launchctl.calls" ]' "own-server installation does not invoke launchctl"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --own-server --no-cold-helper --label local.icuda.ownnocold; rc=$?
PL=$A/local.icuda.ownnocold.plist
check '[ "$rc" = 0 ] && plutil -lint "$PL" >/dev/null && ! plutil -p "$PL" | grep -q -- "--cold-helper" && [ "$(x ProgramArguments.5)" = 100 ] && [ "$(x ExitTimeOut)" = 270 ]' "own-server without the helper keeps its shorter grace and timeout"

echo "9: cold helper opt-out, and the old opt-in flag, in a fake prefix only"
inst --i-understand-this-writes-a-launch-agent --prefix "$D/nocold-prefix" --agents-dir "$A" --listen "$L" --log "$G" --build "$B" --label local.icuda.nocold --no-cold-helper; rc=$?
PL=$A/local.icuda.nocold.plist
check '[ $rc = 0 ] && plutil -lint "$PL" >/dev/null && [ -x "$D/nocold-prefix/libexec/icuda/icudad" ] && [ ! -e "$D/nocold-prefix/libexec/icuda/icuda-cold" ]' "--no-cold-helper writes a valid plist and copies no helper"
check '! plutil -p "$PL" | grep -q -- "--cold-helper"' "--no-cold-helper passes no helper to icudad"
check '[ "$(x ProgramArguments.5)" = 100 ] && [ "$(x ExitTimeOut)" = 150 ]' "without the helper, the shorter stop grace and launchd timeout"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --label local.icuda.cold --enable-cold-helper; rc=$?
PL=$A/local.icuda.cold.plist
check '[ $rc = 0 ] && plutil -lint "$PL" >/dev/null && cmp -s "$B/icuda-cold" "$P/libexec/icuda/icuda-cold"' "--enable-cold-helper is still accepted: helper copied, valid plist"
check '[ "$(x ProgramArguments.14)" = --cold-helper ] && [ "$(x ProgramArguments.15)" = "$P/libexec/icuda/icuda-cold" ]' "the helper is an explicit icudad argument"
check '[ "$(x ProgramArguments.5)" = 240 ] && [ "$(x ExitTimeOut)" = 300 ]' "helper stop grace and launchd timeout cover its bound"
check '[ ! -e "$D/launchctl.calls" ]' "the helper never invokes launchctl"
mkdir "$D/nohelper-build"
for f in icudad icuda-supervise icuda-bmclear; do cp "$B/$f" "$D/nohelper-build/$f"; done
inst --i-understand-this-writes-a-launch-agent --prefix "$D/nohelper-prefix" --agents-dir "$D/nohelper-agents" --listen "$D/nohelper.sock" --log "$D/nohelper.log" --build "$D/nohelper-build"; rc=$?
check '[ $rc = 2 ] && [ ! -e "$D/nohelper-prefix" ] && [ ! -e "$D/nohelper-agents" ]' "by default a missing helper is refused before any installation writes"
inst --i-understand-this-writes-a-launch-agent --prefix "$D/nohelper-prefix" --agents-dir "$D/nohelper-agents" --listen "$D/nohelper.sock" --log "$D/nohelper.log" --build "$D/nohelper-build" --no-cold-helper; rc=$?
check '[ $rc = 0 ] && [ ! -e "$D/nohelper-prefix/libexec/icuda/icuda-cold" ]' "with --no-cold-helper a build without the helper installs"

echo "10: combined server ownership and cold helper stop budget"
inst --i-understand-this-writes-a-launch-agent "${COMMON[@]}" --label local.icuda.both --own-server --enable-cold-helper; rc=$?
PL=$A/local.icuda.both.plist
GRACE=$(x ProgramArguments.5) ETO=$(x ExitTimeOut)
check '[ $rc = 0 ] && plutil -lint "$PL" >/dev/null && [ "$(x ProgramArguments.8)" = --server ] && [ "$(x ProgramArguments.18)" = --cold-helper ]' "both options are passed to their respective processes"
check '[ "$GRACE" = 240 ] && [ "$ETO" = 410 ] && [ $(( GRACE * 1000 + OWN_EXTRA )) -le $(( ETO * 1000 )) ]' "the combined stop budget fits ExitTimeOut"

echo "test-install: $checks checks run, $fails failed (logs in $D)"
[ $fails = 0 ] && [ $checks -gt 0 ]
