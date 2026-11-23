# icudad under launchd (phase 1)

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
| `ExitTimeOut` | 150 | ≥ 90 as the task asks. Covers the grace and the clear (above). |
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
