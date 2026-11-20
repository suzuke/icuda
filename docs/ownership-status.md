# Ownership (phase 1) status, branch feat/ownership, 2026-11-20

Stopped at the owner's request (usage). Not merged, not pushed. Mocks only: nothing has been run on the card, and nothing has been installed.

## Done and tested (mocks)

| Commit | Item |
|---|---|
| 8d35526 | `icuda-bmclear` (icudad/bmclear.c), the one-shot clear. test-bmclear: 33 checks. |
| 3b67508 | `icuda-supervise` (icudad/supervise.c) and `launchd/`: the plist template, `install.sh` and README. test-install: 26 checks, fake prefix only. test-own-crash: 42 checks (SIGKILL, SIGSEGV and SIGABRT of icudad with bus mastering on; the clear starts within 0 ms and the mock ends 0x0002). |
| d530a75 | icudad changes, listed below. |
| c24e929 | Card test stage 3 (`kill-client.sh --kill-icudad`): rehearsal cases 21-25 in test-card-mock (127 checks), the zh-TW runbook section, the roadmap note. |

The icudad changes in d530a75:

- A stop cuts a WEDGED attempt short (`tg_conn_set_cut`).
- Each wake pipe has a single reader (the lost wake-up). This is fixed by construction and was not reproduced; `reply_side_end` covers the adjacent behaviour only.
- The recycle connects the next session before closing the old one.
- If the queue slot is taken, the recycle is deferred.
- Every new session is confirmed by a clear before any client is served; `--confirm-start` does this for the first session.
- 8 new owntest cases, all RED on c9bf8b1 (`make test-red-own`).

On c24e929, `make -B && make test && make test-asan && make test-tsan && make test-card-mock && make test-red-own` all passed. `make analyze` failed on one dead store in supervise.c. It is fixed in the last commit: analyze is clean, and test-own-crash passes (42 checks).

## Incomplete (known issues, from review)

1. **Stage 3 verdict vs preflight.** macuda's preflight ABORTs on DART error data that has latched ("new DART error data"). Stage 3 expects faults before the clear, so on the card it would always FAIL on "preflight afterwards". Fix: when that reason is the only one and fault lines were seen before the mark, report it instead of gating on it. Then add a rehearsal case with an `ok-then-abort` preflight and a fake kernel stream (a test-only knob such as `KC_KERNLOG_CMD`).
2. **Stage 3 splits kern-stream.log by line count**, taken 1 s after the clear. `log stream` delivers lines late, so a fault from before the clear can be counted as "after". Fix: split on each line's own timestamp, compared with `KMARK`.
3. **install.sh permissions and paths.** It runs `chmod 700` on the listen socket's parent even when that directory already existed. Fix: only chmod a directory it created. It should also reject `\` in paths (sed). Add a test for both.
4. **owntest isolation across worktrees** (the coordinator's report: 28 of 160 checks failed with "the mock started" while another worktree ran owntest). Not investigated beyond reading the code. Paths are per run (/tmp/icuda-p0.XXXXXX), and the shm names and sockets are per pid; no shared name was found. The 5 s `tgc_wait_path` under heavy parallel load (test-asan) is a suspect. Next step: run two `build/owntest build` at the same time, with no other load, and read which case fails first. Then add that concurrency check.
5. **Minor.** kill-client.sh's `WORST_S` does not count the confirm after a recycle; the 120 s default still covers it. The recycle defer cap is 64. The real client maps 14 buffers (card logs), so a deferred session leaves enough room.

## Next steps

1. Items 1-3 above, then the whole chain again.
2. Item 4: reproduce, fix, and add a two-owntests-at-once check.
3. On the card, with the owner present: re-run stages 1 and 2 on this branch first. The recycle path changed (pre-connect and confirm), and both stages passed only on the old one.
4. Stage 3 (`--kill-icudad`) only by the owner's decision, after items 1-2. It triggers the dext bug on purpose.
5. Before any install, the owner decides on the two opt-ins baked into the plist (`ICUDAD_REAL_CARD_OK=1`, `ICUDA_BMCLEAR_REAL_OK=1`) and on the automatic SIGKILL-then-clear at the end of the 100 s grace. Do not install a LaunchAgent before then. Its preflight pattern makes card tests refuse while it runs.
6. Still open by design: a supervisor killed on its own leaves the clear to the next start, at least ThrottleInterval later. A forced recycle while someone is queued, and any process served while icudad is not running, need a protocol unmap or a server that serves icudad only.
