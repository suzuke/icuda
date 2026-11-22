# Fast clear after an icudad crash

## Design

Use the existing `icuda-supervise` process as the watcher: it starts icudad as its own child, waits for that child's exit with kqueue, and on any exit other than icudad's verified exit 0 starts the separate `icuda-bmclear` helper immediately. The helper opens its own session to the same upstream, clears PCI_COMMAND bus-master bit 2, and reads it back. This is independent of launchd's restart throttle. The stage-3 runner already launches exactly this supervisor, checks the parent-child relationship before the intentional kill, and rehearses the sequence with a fake server and client.

The watcher does not clear while its child is alive: it waits for the specific child to exit, or, after a requested stop and the configured grace, kills that child and waits for it. The helper is started only afterwards. A normal exit 0 requires icudad's own verified clear, so no second clear runs. A startup clear runs before the child is created. The upstream socket is supplied by the supervisor to both child and helper; conflicting overrides are rejected. A failed readback is reported as failure, never as proof of a clear.

To make the stage-3 prerequisite measurable, record a monotonic timestamp immediately before sending SIGKILL and another after the supervisor exits and has verified the clear. Require a nonnegative interval no greater than 5 seconds for a stage-3 PASS. This is a conservative upper bound: it also includes signal delivery, scheduling, the script's intervening `sync`, waiting for the supervisor, and observation latency. A late or unavailable measurement fails the rehearsal even if the clear eventually succeeds. The mock rehearsal asserts both this bound and bus-master readback. It also tests the timing rule at its boundaries without a device.

## Limits and deployment

This does not guarantee a physical clear in five seconds: a wedged server, queued unrelated session, stalled device, system scheduling, or the supervisor itself dying can prevent or delay it. In those cases the helper reports failure or hits its hard bound, and operator intervention may be required. Closing the upstream session before the helper connects leaves a real DMA exposure window; a server-side clear before DMA teardown is the stronger fix. The existing startup clear is only recovery if the supervisor itself is killed, not a fast-clear guarantee. This change neither installs nor starts launchd and provides mock evidence only. A real stage-3 run and deployment remain the owner's decisions.
