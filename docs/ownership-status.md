# Ownership (phase 1) status, branch feat/ownership, 2026-11-20

**Superseded (note added 2026-11-25).** This page records the branch as it stood on 2026-11-20. The owner declared
phase 1 done on 2026-11-23; the current status is the forward roadmap in [roadmap.md](roadmap.md) (phase 1) and its
dated notes. Since this page was written, per those notes:

- The ownership work was reviewed and its four must-fix findings were fixed. It reached main in reworked form, not
  as these commits: `git cherry main origin/feat/ownership` lists 3b67508, d530a75 and c24e929 as not in main.
- Next step 1: the gate was run in a clean clone on 2026-11-24 (roadmap phase 2, the install-guide item) and re-run on
  `b85ca96` on 2026-11-25: PASS, reduced, test-card-mock 233 checks with 0 failed; the boot-trace replay did not run
  (roadmap phase 2, the gate re-run note).
- Next step 3: card fault stages 1 and 2 were re-run on the new recycle path on 2026-11-22, owner present. Both passed.
- Next step 4: stage 3 (`--kill-icudad`) was run twice on the card on 2026-11-23. Neither run panicked. Each run had
  one ignored DART event after the kill; in the second run it came before the clear, and in the first its order
  against the clear could not be shown. The first run is not a PASS by the repo rule. The second
  passed only a reading rule written for that run; the repo rule in `test/card/kill-client.sh` would still fail it.
- Next step 5: the owner validated the two plist opt-ins and the 100 s stop grace on the card on 2026-11-23 (boot,
  model, client kill, service stop), with the LaunchAgent installed. The owner then disabled automatic loading.
- Next step 6: the parent watch is in place (supervised icudad attempts its own clear when its parent dies; roadmap,
  the 2026-11-22 stage note). The residue it names is still open (roadmap, phase 1 "Still open within the current
  protocol").
- Still open, with no later record: next step 2 (the isolation failure). A stuck server, a competing
  session and a dead supervisor are covered on mocks only.

The text below is the original 2026-11-20 status.

Stopped at the owner's request (usage). Not merged, not pushed. Mocks only: nothing has been run on the card, and nothing has been installed.

## Done and tested (mocks)

| Commit | Item |
|---|---|
| 8d35526 | `icuda-bmclear` (icudad/bmclear.c), the one-shot clear. test-bmclear: 33 checks. |
| 3b67508 | `icuda-supervise` (icudad/supervise.c) and `launchd/`: the plist template, `install.sh` and README. test-install: 26 checks, fake prefix only. test-own-crash: 42 checks (SIGKILL, SIGSEGV and SIGABRT of icudad with bus mastering on; clear dispatch was logged 0 ms after observing death and the mock ended 0x0002). |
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

## Offline follow-up after rebasing onto main

- Stage 3 classifies kernel faults by their event timestamps and fails closed on unparseable timestamps. A fault before the kill is unexpected too, and a preflight abort is never forgiven. Offline synthetic evidence and a mock rehearsal cover the rules.
- The installer leaves an existing socket directory's permissions unchanged and refuses backslashes in paths; `test-install` checks both. The plist retains `ProcessType Interactive`.
- The reported cross-worktree owntest collision did not reproduce: concurrent ownership and trace worktrees passed 345 and 299 checks. `make test-own-isolation` repeats two independent runs; no root cause is claimed.
- `WORST_S` still omits the confirm after a recycle; the default 120 s covers it. Gate and card evidence must be reported separately.

## Next steps

1. Run the clean-tree gate and the offline mock rehearsals.
2. The earlier isolation failure remains unexplained; retain the two-run check and investigate if it recurs.
3. On the card, with the owner present: re-run stages 1 and 2 on this branch first. The recycle path changed (pre-connect and confirm), and both stages passed only on the old one.
4. Stage 3 (`--kill-icudad`) only by the owner's decision, after items 1-2. It triggers the dext bug on purpose.
5. Before any install, the owner decides on the two opt-ins baked into the plist (`ICUDAD_REAL_CARD_OK=1`, `ICUDA_BMCLEAR_REAL_OK=1`) and on the automatic SIGKILL-then-clear at the end of the 100 s grace. Do not install a LaunchAgent before then. Its preflight pattern makes card tests refuse while it runs.
6. The supervised icudad now watches its supervisor and attempts a verified clear if that parent dies; startup refuses to launch another child when its first clear fails. If both die or icudad wedges after losing its supervisor, a timely clear is still not guaranteed. A forced recycle while someone is queued, and any process served while icudad is not running, need a protocol unmap or a server that serves icudad only.
