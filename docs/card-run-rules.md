# Verdict rules fixed before the 2026-11-23 card runs

Two card runs cited in [roadmap.md](roadmap.md) were judged by rules written down before the run started. The scripts
that held them are not in this repository: they name this machine's paths and macuda's client binaries
(`~/icuda-card-logs/scripts/stage3b.sh` and `soak.sh`). Every rule is carried over with nothing added or dropped; only layout and tense changed, so that the results
can be read against them.

## Stage 3, second run

icudad SIGKILLed mid-decode on the resident LaunchAgent, with the client's own safety nets off. Kernel fault lines
come from `log show` only; supervisor lines carry milliseconds.

| A fault line that falls | Reading |
|---|---|
| later than the supervisor's "owned-server clear verified" line | after the clear: a finding, FAIL |
| earlier than the supervisor's "owned-server clear started" line | in the expected window before the clear |
| between "clear started" and "clear verified" (a few ms) | ambiguous, reported as such |
| earlier than the kill | FAIL (not caused by the kill) |

Also required: the clear read bus master on and then read it back off, preflight OK afterwards, the job back up, and
the start cold helper bringing the card cold with no client run.

This is not the rule `test/card/kill-client.sh` applies. The repository's rule fails on any DART fault line from the
second of the kill onwards, so it fails both stage 3 runs of 2026-11-23. Each had one ignored DART event shortly after
the kill: in the second run it came before the supervisor's clear started, and in the first the order could not be
shown. That event is accepted residue (roadmap, phase 1), and removing it needs the dext or server fix. Until then a
stage 3 run through `kill-client.sh --kill-icudad` is expected to report FAIL for that one event. The repository's rule
is left as strict as it is.

## Soak

Everyday load through the resident LaunchAgent (owned server and cold helper) for 90 minutes. Client binaries and
models were macuda's. The clients got only `TINYNV_SOCKET` and a `TINYGPU_APP` that cannot start a server, and kept
their own safety nets on. Runs were back to back: five of six were 0.5B q8 with `-n 256`, every sixth was 7B q4 with
`-n 128`, with the same greedy prompt each time. Every 10 minutes, between runs: preflight and a resource sample.

FAIL if any of:

- a client exit code other than 0, or a run killed by the 10-minute per-run watchdog;
- a run's stdout differing from that model's first run (greedy decoding must be identical);
- any kernel fault line in the whole window (DART exception, `_dartErrorHandler`, InvalidPTE, PTE invalid, Read
  Response);
- any preflight not OK;
- the dext instance line changing;
- the supervisor, icudad or TinyGPU server pid changing (an unplanned restart);
- the job not running at the end;
- fewer than 20 runs;
- any "icudad started" line in the job log during the window (a restart under the same supervisor).

SUSPECT, reported and not a failure:

- icudad or server RSS at the end above 1.5 times its first sample after warm-up (the 10-minute sample);
- icudad's open-fd count at the end above its warm-up count plus 5;
- a model's last-quarter median t/s below 90% of its first-quarter median.

The result is in roadmap.md, phase 2: 846 runs, PASS.
