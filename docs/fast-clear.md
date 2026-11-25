# Fast clear after an icudad crash

## Design

Use the existing `icuda-supervise` process as the watcher: it starts icudad as its own child, waits for that child's exit with kqueue, and on any exit other than icudad's verified exit 0 starts the separate `icuda-bmclear` helper immediately. The helper opens its own session to the same upstream, clears PCI_COMMAND bus-master bit 2, and reads it back. This is independent of launchd's restart throttle. The stage-3 runner already launches exactly this supervisor, checks the parent-child relationship before the intentional kill, and rehearses the sequence with a fake server and client.

Normally the watcher waits for its child to exit, or, after a requested stop and the configured grace, kills and reaps it before starting the helper. A normal exit 0 requires icudad's own verified clear, so no second clear runs. A startup clear must verify before the child is created; a timeout or failed readback stops startup, including when another live session holds the server. If process-exit event registration fails, bounded polling still reaps the child and handles stop signals. The upstream socket is supplied by the supervisor to both child and helper; conflicting overrides are rejected.

An exit notification can precede a successful nonblocking reap. After such a notification the watcher polls for up to two seconds and keeps handling stop signals. If it still cannot establish that the child was reaped, it starts the bounded clear anyway and exits 3, logging separately whether the clear was verified. If the old session is still live, the one-client server queues the helper; if it is not served before its deadline, it writes nothing and reports failure. A clear helper that cannot be reaped is never reported as verified. A failed reap after a grace SIGKILL takes the same path.

On the unreaped-but-alive path, a helper queued behind the old session runs to its full deadline (20 seconds by default) before the supervisor exits 3, delaying launchd's group kill and restart by about that long. While the old session holds the server, this queued attempt cannot close that session or trigger the DMA-teardown panic associated with its closure. Other failures or a later session closure remain outside that assurance.

The supervised icudad also watches the supervisor's process exit. If the watcher dies, icudad stops serving, drains its current session and attempts its own verified clear before closing it. It refuses to connect if it cannot establish that watch. This removes the ordinary live-orphan case, but it is not an independent guarantee if both processes die or icudad itself wedges after its supervisor is gone; an unresponsive or queued server can still block recovery.

To make the stage-3 prerequisite measurable, record a monotonic timestamp immediately before sending SIGKILL and another after the supervisor exits and has verified the clear. Require a nonnegative interval no greater than 5 seconds for a stage-3 PASS. This is a conservative upper bound: it also includes signal delivery, scheduling, the script's intervening `sync`, waiting for the supervisor, and observation latency. A late or unavailable measurement fails the rehearsal even if the clear eventually succeeds. The mock rehearsal asserts both this bound and bus-master readback. It also tests the timing rule at its boundaries without a device.

## Limits and deployment

This does not guarantee a physical clear in five seconds: a wedged server, queued unrelated session, stalled device, system scheduling, or both processes dying can prevent or delay it. In those cases operator intervention may be required. Closing the upstream session before the helper connects leaves a real DMA exposure window; a server-side clear before DMA teardown is the stronger fix. The supervisor's dispatch log measures from when it observed the child's death, not from the death itself; only the rehearsal's kill-to-verified-clear upper bound includes observation delay. This change neither installs nor starts launchd and provides mock evidence only. A real stage-3 run and deployment remain the owner's decisions.

**Update 2026-11-25: card runs on 2026-11-23, owner present** (the roadmap's note "Owned server, cold helper and
stage 3 on the card"). Stage 3 (icudad SIGKILLed mid-decode) was run twice. Neither run panicked, and launchd restarted
the job each time.

- First run: the supervisor's clear read 0x0007 and read back 0x0003 in 2.4 ms. One DART event (4 kernel lines,
  "Ignored") came 53 ms after the kill. The supervisor log had one-second resolution, so the clear's order against
  that event could not be shown. Not a PASS by the repo rule in `test/card/kill-client.sh`.
- Second run, with millisecond supervisor timestamps: one DART event (4 lines, "Ignored") at +59.7 ms after the kill by
  `log show` (+32.5 ms by `log stream`). The supervisor saw the death at +66.1 ms and started the clear at +105.1 ms
  (read 0x0007, read back 0x0003, 2.1 ms). No fault after the clear. PASS only by a reading rule written for this run;
  the repo rule would still fail it.
- In neither run did the userspace clear get ahead of that DART event. Removing it needs the dext or server fix
  reported upstream (tinygpu_releases#3) or D0 (iCuda's own dext). Two runs are the whole card evidence.
- The same afternoon, a SIGKILL of the idle owned server gave a restart, a clear and a confirmed session within about
  1 s.

A wedged server, a queued unrelated session and a dead supervisor are still covered on mocks only. The limits above
still hold.
