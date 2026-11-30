# icudad under launchd (phase 1)

This resident service is the recommended everyday mode. `icuda-supervise` owns the TinyGPU server and keeps
`icudad` listening at `~/Library/Application Support/icuda/icudad.sock`; clients use that socket instead of opening
the card owner directly.

Files: `icudad.plist.in` (the job, a template), `install.sh` (writes it and copies three binaries; it never
loads anything), the supervisor `icudad/supervise.c` (`icuda-supervise`), the clear `icudad/bmclear.c`
(`icuda-bmclear`). Tests: `make test-install` (fake prefix only), `make test-own-crash` (mocks only).

## The mechanism: a supervisor parent, not launchd alone

When icudad dies, its upstream closes, server.c ends the session and the dext's `Stop_Impl` completes every DMA
mapping with bus mastering still on. macuda saw DART faults 52 ms later and a panic within about 30 s. The clear
must come at once.

- launchd has no "run this when the job exits abnormally" hook (launchd.plist(5)). `KeepAlive` only restarts the
  job, throttled to once every `ThrottleInterval` (10 s by default). A restarted icudad clearing at its start is
  10 s late at best, and never if it does not start.
- So the job is `icuda-supervise`. It is icudad's parent, already waiting on `kevent(EVFILT_PROC, NOTE_EXIT)`, and
  it spawns `icuda-bmclear` the moment icudad is gone by anything but exit 0. In the mock rehearsal the clear
  starts 0 ms after the watcher observes the death, and the whole clear takes about 7 ms. This dispatch figure excludes
  any delay before observation; the stage-3 kill-to-verified-clear upper bound includes it.
- One rule, fail-safe: clear after every exit but 0. icudad exits 0 only after its own verified clear (or in
  `--readonly`, which maps no DMA). No list of exit codes has to be kept in step.
- If the child cannot be reaped after an exit notification, the supervisor still attempts the bounded clear, reports
  whether it verified, and exits 3 for attention. A helper queued behind a live session writes nothing before service.
- **The clear first.** The supervisor runs and verifies the clear before starting icudad; if it fails, no child starts.
  Supervised icudad watches its parent and, if it dies, stops and attempts to clear its current session. If both die or
  the orphan wedges, the next startup clear is recovery, not a guarantee of a timely clear.
- **The stop grace.** A stop is passed on to icudad. If icudad still runs `--grace-s` (100 s) after the first
  stop (WEDGED, with the server not answering), the supervisor SIGKILLs it and runs the clear. This is icudad's
  documented operator choice (b), made automatically, because the alternative is worse: launchd's SIGKILL after
  `ExitTimeOut` takes the whole group, and then nobody clears.
- **The timing contract.** grace (100 s) + the clear's hard bound (34.5 s) < `ExitTimeOut` (150 s). The grace is
  also longer than icudad's worst stop with its default deadlines (75 s). `test/install-test.sh` checks both on
  the plist the installer writes.

## A user agent, not a system daemon

- The TinyGPU server's socket is `${DARWIN_USER_TEMP_DIR}tinygpu.sock`, a per-user directory. The server is
  TinyGPU.app, a process of the user's GUI session, and lives as long as that session.
- A LaunchAgent with `LimitLoadToSessionType Aqua` lives in the same session. It starts when the server can be
  there and is stopped when the server goes.
- A LaunchDaemon would run as root: a larger attack surface for nothing. It would also need to find one user's
  temp directory, and would outlive the server it serves.
- The socket is found with `--real`, which uses confstr(`_CS_DARWIN_USER_TEMP_DIR`). Nothing is baked from the
  installer's `TMPDIR`.

## What the plist sets, and why

| Key | Value | Why |
|---|---|---|
| `ProgramArguments` | supervise `--real`, grace 100, clear deadline 20000, then `icudad --card --confirm-start --listen PATH` | The supervisor adds `--upstream` itself, so icudad and the clear can never name two different servers. It refuses an icudad argv that names one. |
| `EnvironmentVariables` | `ICUDAD_REAL_CARD_OK=1`, `ICUDA_BMCLEAR_REAL_OK=1` | The two real-socket opt-ins. **The owner's decision**: installing this plist is consenting to them. |
| `KeepAlive` | `{SuccessfulExit = false}` | Restarted after any exit but 0. A stop (exit 0) leaves it stopped. |
| `RunAtLoad` | true | |
| `ThrottleInterval` | 10 | launchd's default, stated. |
| `ExitTimeOut` | 150 by default; 270 with server ownership | Covers the stop paths described below. |
| `ProcessType` | Interactive | |
| `LimitLoadToSessionType` | Aqua | The GUI session the server lives in. |
| `StandardInPath`, `StandardOutPath`, `StandardErrorPath` | /dev/null, the log | The supervisor and icudad time-stamp their own lines. |

Not set, on purpose:

- `EnableTransactions`: an idle job would be SIGKILLed at once.
- `EnablePressuredExit`.
- `AbandonProcessGroup`: launchd must take icudad with the supervisor.

## Installing (the human's step)

`launchd/install.sh --i-understand-this-writes-a-launch-agent --prefix DIR` writes the plist, copies the
binaries and prints the `launchctl bootstrap` command. Without that flag it writes nothing. It never runs
`launchctl`. Load the job only with the owner present and the card in view.

For the recommended owned-server setup, from the repository root:

```sh
bash toolchain/setup.sh   # once per clone: pinned CUDA inputs from the local Docker image
nice -n 19 make -j2
bash launchd/install.sh --i-understand-this-writes-a-launch-agent --prefix "$HOME/.local" --own-server --enable-cold-helper
launchctl bootstrap "gui/$(id -u)" "$HOME/Library/LaunchAgents/local.icuda.icudad.plist"
```

Stop it with `launchctl bootout "gui/$(id -u)/local.icuda.icudad"`. Start the already-installed job again with the
`launchctl bootstrap` line above. The installer deliberately does not load or unload anything.

## Switching temporarily to the standalone server for card tests

`test/card/kill-client.sh` requires a standalone TinyGPU server, not the resident owner. With the owner present and
the card idle:

```sh
launchctl bootout "gui/$(id -u)/local.icuda.icudad" && {
  nohup /Applications/TinyGPU.app/Contents/MacOS/TinyGPU server "${TMPDIR}tinygpu.sock" \
    </dev/null >"${TMPDIR}tinygpu-card-test.log" 2>&1 &
  printf '%s\n' "$!" >"${TMPDIR}tinygpu-card-test.pid"
}
# Run the documented kill-client card tests, one at a time.
```

After the tests finish and the bus-master clear is verified, paste this block. It shows the recorded process
and asks you to confirm its identity before sending SIGTERM. The socket scan covers both the /var and /private/var
spellings by matching the filename.

```sh
(
  : "${TMPDIR:?TMPDIR must be set}"
  test_server_pid=$(cat "${TMPDIR}tinygpu-card-test.pid") || exit 1
  case "$test_server_pid" in
    ''|*[!0-9]*) echo "not removing: invalid standalone server PID"; exit 1 ;;
  esac
  if ! [ "$test_server_pid" -gt 1 ] || ! ps -p "$test_server_pid" -o command=; then
    echo "not removing: standalone server PID $test_server_pid has exited or cannot be identified"
    exit 1
  fi
  printf 'Type yes if this is the standalone TinyGPU server you started: ' >/dev/tty
  read -r confirmed </dev/tty && [ "$confirmed" = yes ] || { echo "not confirmed; nothing removed"; exit 1; }
  kill -TERM "$test_server_pid" || exit 1
  seconds=0
  while kill -0 "$test_server_pid" 2>/dev/null; do
    if [ "$seconds" -ge 15 ]; then
      echo "not removing: timed out waiting for standalone server PID $test_server_pid"
      exit 1
    fi
    sleep 1
    seconds=$((seconds + 1))
  done

  if servers=$(pgrep -fl 'TinyGPU server'); then
    printf 'not removing: TinyGPU server still running\n%s\n' "$servers"
    exit 1
  elif [ "$?" -ne 1 ]; then
    echo "not removing: pgrep could not check for TinyGPU servers"
    exit 1
  fi
  unix_sockets=$(lsof -U) || { echo "not removing: lsof could not list UNIX sockets"; exit 1; }
  if holders=$(printf '%s\n' "$unix_sockets" | grep -F tinygpu.sock); then
    printf 'not removing: socket is held\n%s\n' "$holders"
    exit 1
  elif [ "$?" -ne 1 ]; then
    echo "not removing: could not check lsof output"
    exit 1
  fi
  rm -f "${TMPDIR}tinygpu.sock" &&
    launchctl bootstrap "gui/$(id -u)" "$HOME/Library/LaunchAgents/local.icuda.icudad.plist"
)
```

The supervisor refuses startup (exit 3) when that stale pathname remains; the reason is written to
`~/Library/Logs/icuda/icudad.log`.

## Optional server ownership

The default installer still expects the manually started server. `--own-server` instead writes a plist that asks
`icuda-supervise` to launch `/Applications/TinyGPU.app/Contents/MacOS/TinyGPU server SOCK`. The server is its direct
child under a PTY, so its output is line-buffered in the job log. Before starting the server, the supervisor starts
a detached PTY logger in its own session; it holds and drains the master into the job log even after an unverified
supervisor exit, and exits once the server closes the slave. If the log cannot be written, it keeps draining so the
server does not lose its PTY. A failed logger setup refuses to start the server. The supervisor gives its socket 10 s to appear
(plus at most one bounded process check), verifies a clear, and only then starts `icudad --confirm-start`. It retains an exclusive `flock` on
`${DARWIN_USER_TEMP_DIR}icuda-tinygpu-server.lock` while it owns the server. Any future iCuda server starter must use
that same per-user lock around its process and socket checks and start; there are no other iCuda server starters today.

Before starting, the supervisor refuses if a TinyGPU server process exists anywhere on the machine or any object
already occupies the socket path. It does not probe an existing socket by connecting: a full backlog can refuse a
connection while a listener is alive. After its own server dies, it may remove only the socket whose device and inode
it recorded, after `lsof` reports no process holding that pathname and a final inode recheck; lsof errors or timeouts
refuse recovery. lsof matches the exact bound pathname, so the supervisor requires an absolute canonical socket path
and passes it verbatim to both the server and lsof. The internally generated `--real` path is canonicalized first. A stale socket on initial startup is left for the operator to investigate and remove when safe; the refusal line prints the steps (no TinyGPU server process, no lsof holder under either the /var or the /private/var spelling, then remove the file). It is not removed automatically: with no recorded inode the only guards would be the process scan and lsof, and lsof matches the bound spelling, so a listener bound as /var/... looks unheld when queried as /private/var/.... A reboot empties the per-user temp directory (2026-11-23: nothing in it was older than the boot), so this arises only after an unclean end without a reboot. The real TinyGPU server leaves its socket file behind when stopped with SIGTERM (seen on the card 2026-11-23), so after a verified stop the supervisor removes its own server's socket under the same checks (recorded device and inode, no lsof holder, inode recheck); it never does so after an integrity failure. If removal is refused it logs a warning, and the next start refuses until the operator removes the file. Once started, it checks the process set and the socket's device and inode. On a duplicate or changed socket,
it logs an alert, asks icudad to clear and exit, and exits nonzero; it never signals the foreign process. It kills its
own server after a verified clear in this case, because TinyGPU may unlink the pathname on exit and could otherwise
remove a foreign listener's replacement socket. If the clear cannot be verified, the supervisor exits nonzero for
operator attention without deliberately signalling its server. A server left running is detected by the next startup;
its continued survival is not guaranteed if launchd or the operating system terminates the job's processes.

On server death, it logs the status, starts two private `ioreg -l -w0` snapshots in the configured log directory at
once and after five seconds, kills and reaps the icudad child whose upstream disappeared, restarts the server immediately,
and requires another verified clear before starting a new icudad. It permits one restart per supervisor run; a second
server death exits nonzero. launchd can restart a failed job at its configured throttle interval. Snapshot and restart
do not prove a clear if the device or server is unavailable. If the server's state or a clear helper's reap is unknown,
the supervisor refuses to start another session and exits nonzero; icudad's parent watch attempts its own clear if it is
still alive. On an ordinary stop, icudad clears first, then the server
is stopped and reaped. With ownership, ExitTimeOut is 270 s (410 s with the cold helper's 240 s grace). The stop
test budgets the grace, two 34.5 s clears, a 10 s restart wait, 4 s for two child reaps, 32 s for process scans,
4 s for the lsof check, 4 s for logger startup/reap, 7 s for server TERM/KILL, 13 s for snapshots and at least 10 s margin. It covers server
death during a stop as well as the normal path. The cold helper's teardown is inside its longer grace.

**Owner switch-over:** with the card idle, stop the manually started server, install the `--own-server` plist and then
bootstrap it. The installer only writes files and prints commands; it does not perform any of these steps. While this
job is active, do not run macuda programs directly or `tools/tinygpu-server.sh`; use icudad's socket. The lock only
coordinates cooperating starters. An uncooperative program can race between the checks and its own bind, and detection
afterwards does not prevent a momentary duplicate. The private mock reproduction is documented in the queue 7 report.

**The duplicate check reads command-line text, then the executable.** Before starting a server and every 500 ms
after, the supervisor lists candidates with `pgrep -f '(^|/)TinyGPU server([[:space:]]|$)'` (`icudad/server_owner.inc`)
and asks the kernel for each candidate's executable (`proc_pidpath`). A candidate is counted as a server when the
file name of its executable is `TinyGPU` (letter case ignored), in whatever directory, so a server started from another copy of
the app is still counted. It is not counted when its executable is another program (a `pgrep -f` or `grep` for that
path, a shell or `perl` holding it as an argument), or when it no longer exists by the time it is checked (the
kernel reports a zombie the same way). Every other outcome counts it: if its executable cannot be read for any other
reason, for example because the file was deleted while the process runs, it is treated as a server. A child forked
by a server runs the server's executable until it executes another program, so it is counted as before. A shell
that is about to `exec` the server is not counted, but the server is counted at the next scan after the `exec`. Not
detected, as before: a server whose command line lacks that text. Newly not detected: a server started through a
link named `TinyGPU` that points to a file with another name, and a server whose executable file was renamed while
it runs, because the kernel reports the file's current name. For the same reason `--server` must name a file whose
own name, after symlinks, is `TinyGPU` (`install.sh` passes the app's binary); otherwise the supervisor does not
count its own server, and startup fails as if the socket never appeared (exit 3). A count other than one ends the
session (verified clear, owned server stopped), and the job then refuses to start until the socket file is removed
by hand. `test/owner-server-test.sh` (sections `decoy`, `decoy-loop`, `exe-unknown`) exercises these rules with the
stand-in `FakeTinyGPU`.

**An installed supervisor keeps the text-only check until it is replaced.** A supervisor built before the executable
check counts every process whose arguments hold that text. The copy in `~/.local/libexec/icuda/` keeps that
behaviour until the owner rebuilds `icuda-supervise`, installs it and restarts the job; rebuilding the repository
alone changes nothing that is running. With such a supervisor active, spell such patterns `TinyGPU[ ]server`.
`test/pgrep-pattern-test.sh` (part of `make test`) still fails when a script in this repository holds the literal.
Measured on 2026-11-29 with a stand-in name (`XyzGPU`) against the text-only check: a loop of `pgrep -f` with the
literal path was counted in 73 of 100 scans; with the `[ ]` spelling, in 0 of 100.
Checked on the card on 2026-11-23, owner present (docs/roadmap.md, the note "Owned server, cold helper and stage 3 on
the card"): the supervisor started TinyGPU as a LaunchAgent child and dext access worked; a 32-token model ran, exit 0.
A SIGKILL of the idle owned server gave a restart, a clear and a confirmed session within about 1 s (one run). The same
run found that TinyGPU leaves its socket file on SIGTERM; 281a664 added the removal of the supervisor's own stale socket after a verified stop, described in "Optional server ownership" above. The owner accepted the
uncooperative-starter race the same day.

## Optional cold helper (offline-tested; validated on the card 2026-11-23)

The installer accepts `--enable-cold-helper`, which copies `icuda-cold` and passes `--cold-helper PATH` to icudad. It is off by default. The owner validated it on the card on 2026-11-23 (docs/roadmap.md, same note as above): after a client SIGKILL it reset resident firmware in 0.41 s with bus mastering off throughout, and the owner reported the fans back to normal. In the 2026-11-23 soak it ran after each of 846 clients and exited 0 each time (the card was already cold each time). Enabling it remains the operator's choice. After each client, icudad first drains and verifies bus mastering off, then serves the helper on a private socketpair before the next client, then drains and verifies the clear again. With `--confirm-start` (always set by the installer) the helper also runs once at start, on the session just confirmed and before the first client: an icudad that died together with its client (stage 3 on the card, 2026-11-23) otherwise leaves the firmware resident, and the fans loud, until the next client. Clients that arrive during the helper receive a retry message. The helper does not start another helper.

The helper checks the chip and WPR2 register without booting GSP-RM. A genuine zero exits immediately; a resident region uses `tinynv_dev_reset_cold_no_master` (libicuda/src/bringup/dev.c), which resets the function, restores its configuration, waits for the power-on firmware and checks that WPR2 is zero. It keeps bus mastering off and verifies that before and after reset: a failed reset must not re-enable a potentially resident firmware's DMA after the old mappings have been released. This is cheaper than booting and unloading GSP-RM. An unreadable register or failed readback is failure, not a cold verdict. WPR2 down is the driver's cold criterion. On the card (2026-11-23) the reset took 0.41 s in the owned-server run, with the fans back to normal by the owner's report, and 0.41 s again in the start run after the second stage 3; the roadmap records no other reset of resident firmware by the helper.

The private helper has a 45-second hard deadline (`ICUDAD_COLD_MS`, 1–60000 ms); on expiry icudad SIGKILLs it and waits at most 1.5 seconds for a reap before draining and clearing. If a killed child is still unreaped, a detached reaper waits for it and new helpers are skipped until it is reaped; the cold result remains unconfirmed. An upstream call already in progress can take its existing 30-second deadline before the 30-second drain and three 5-second clear calls; if the upstream cannot be drained or cleared, the existing WEDGED policy holds the session instead of claiming safety. A stop during a client or helper is retained through the helper's teardown. With this option the installer sets the supervisor's grace to 240 s and launchd's `ExitTimeOut` to 300 s (410 s with server ownership); use equivalent bounds for any manually supervised installation. Changing default call, drain or clear deadlines requires reviewing those bounds.
