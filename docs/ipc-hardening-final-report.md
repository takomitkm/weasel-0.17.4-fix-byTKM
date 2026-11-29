# IPC hardening — final report

Date: 2026-11-30. Scope: rime/weasel IPC stability — exception propagation,
protocol version handshake ordering, unified fault reporting, TSF exception
boundary, recovery design, installer verification.

## 1. Executive summary

The four referenced PRs (#1983, #1985, #1984 closed unmerged by their author on
2026-11-28; #1914 open) were audited against upstream master `78ca35b` and
carried forward as **six stacked, single-purpose branches**:

| PR | Branch | Purpose | Status |
|---|---|---|---|
| A | `ipc/response-error-propagation` | deserialize failure reaches the response result | code + tests, CI |
| B | `ipc/protocol-version-gate` | version gate runs BEFORE payload deserialization | code + tests, CI |
| C | `ipc/unified-fault-reporting` | one categorized/rate-limited/non-throwing reporter | code + tests, CI |
| D | `tsf/edit-session-hresult` | documented HRESULTs from `DoEditSession` | code + tests, CI |
| E | `ipc/recovery-design` | recovery / circuit-breaker design (no code, review first) | design doc |
| F | `installer/verify-scenarios` | installer scenario tests (residue, interruption, uninstall) | tests + CI |

None of the branches touches upstream history; #1914 (Wujidadi) is neither
modified nor closed — the recovery design consumes its bounded-wait
primitives instead of duplicating them.

## 2. Original problems and evidence

Full evidence trail with file/line references: `docs/ipc-hardening-audit.md`
(ships with PR A). Defect index:

- **D1 (P0)** deserialize failure not propagated (`void` `_StoreCand`/`Styler::Store`).
- **D2 (P0)** version check post-parse, diagnostics-only (#1985).
- **D3 (P1)** modal `MessageBoxA` inside `TryDeserialize` (fixed by #1983, not upstream).
- **D4 (P1)** no exception boundary in `DoEditSession` upstream → host crash 0xc000041d;
  #1983's catch returned the undocumented `TRUE`.
- **D5 (P1)** 5+ ad-hoc `OutputDebugStringW` sites, no classification/rate limit/bad_alloc split.
- **D6 (P1)** pipe errors swallowed silently (`catch (DWORD)` → return 0).
- **D7 (P2)** server-side silent truncation of oversized bodies (`include/PipeChannel.h` clamp).
- **D8 (P2)** stale body buffer parsed when a pipe message is exactly 4 bytes.
- **D9 (P2)** no recovery state machine; retries inline and unbounded.
- **D10 (P2)** installer half-install protection unmerged; scenario gaps (residue,
  interruption, uninstall-with-running-server).

## 3. What was actually changed

- **PR A**: `Deserializer::Store` → `virtual bool`; `_StoreCand`/`Styler::Store`
  report their temp-copy transaction result; `Feed`/`operator()` fail the whole
  response on the first failed line and stop dispatching; unknown keys stay
  ignorable (forward compatibility). 7 new tests.
- **PR B**: two-phase parser — header phase validates `protocol.version` before
  any business line is dispatched; `Unsupported`/`Truncated` states; malformed
  versions refuse the payload; `Missing` (old server) still parses, so the
  old-client/new-server and new-client/old-server pairings keep working
  (compatibility verified in code, matrix in the PR draft). 6 new tests +
  1 policy update (`repeated_responses_classify_independently`).
- **PR C**: `include/IpcFaultReporter.h` — 7 categories, atomic counters,
  first-5-then-1-per-10 s rate limiting, fixed-size ASCII ODS lines, no
  allocation, never throws, never logs payload content; `std::bad_alloc`
  reported as `ResourceExhaustion`. Wired into every former catch site incl.
  the silent `_SendMessage` swallow (D6) and the server's pipe thread. 5 new tests.
- **PR D**: `DoEditSession` returns `S_OK`/`E_FAIL` (documented values; verified
  against the `ITfEditSession`/`RequestEditSession` contract on Microsoft Learn;
  with `TF_ES_ASYNCDONTCARE` the value reaches `phrSession` only on a sync run
  and weasel's only consumer checks `TF_S_ASYNC`). Recovery-at-the-seam test added.
  The barrier remains explicitly **not** a rollback — the comment says so.
- **PR E**: design-only document. One deserialize error never trips the breaker;
  transport faults count; TSF callbacks never sleep/wait/retry; probe = connect
  + Echo + version gate; 12-row transition table; test matrix unit/CI/VM.
- **PR F**: 3 new installer test phases (residue cleanup incl. `weaselx86.dll`
  obsolete file; interrupted-install recovery; uninstall with a running server
  where completion = registry key disappearing, not first-process exit).
  CI timeout 15 → 25 min.

## 4. PR split and dependencies

Stacked in order A → B → C → D → E; F is independent (installer only).
B, C, D contain their predecessors' commits (stack), so each PR description
declares the dependency and the merge order. E is docs-only. Test-file conflicts
that plagued #1983/#1985 are eliminated by the stack.

## 5. Test matrix

| Level | What |
|---|---|
| Unit (fork CI, Debug x64) | 33 response-parser cases total on the C/D tip: PR A propagation (7), #1983 originals (6), handshake classification (10), version gating (6), fault reporter (5, incl. a 4-thread burst) + pipe-barrier recovery (1) |
| CI installer (windows-2022, PS 5.1) | 9 phases: fresh install, stale replace, lock abort, running-server stop, hung `/quit`, residue cleanup, interrupted recovery, uninstall-with-running-server |
| CI workflow precheck | `scripts/precheck_workflows.py` PASS (15 run blocks); clang-format 18 dry-run PASS (same version as CI) |
| VM / manual (NOT CI-verified) | TSF-host COM failure injection; TSF re-entry after exception; AV-locked DLL; power-loss mid-copy; ARM64 mix on ARM hardware; upgrade from a genuine old release; server-restart soak of the recovery module |

## 6. Build matrix

Executed on fork CI (`takomitkm/weasel-0.17.4fix-AIGC`), windows-2022:
msbuild Debug x64 / Release x64 / Release Win32 / Release ARM / Release ARM64
(full upstream matrix), plus `TestResponseParser` Debug x64 build+run.
Local machine: no builds (workstation-only policy for this task); local checks
were static only (clang-format 18 dry-run, `py_precheck`/precheck_workflows for
scripts, Parser::ParseFile for .ps1).

## 7. CI results

All six final tips are **green** (lint + full msbuild matrix + TestResponseParser
Debug x64 executed; F additionally runs the 9-phase installer suite):

| Branch | Final run | Result |
|---|---|---|
| `ipc/response-error-propagation` (A) | [46293844792](https://github.com/takomitkm/weasel-0.17.4fix-AIGC/actions/runs/46293844792) | **success** |
| `ipc/protocol-version-gate` (B) | [46297480833](https://github.com/takomitkm/weasel-0.17.4fix-AIGC/actions/runs/46297480833) | **success** |
| `ipc/unified-fault-reporting` (C) | [46298085179](https://github.com/takomitkm/weasel-0.17.4fix-AIGC/actions/runs/46298085179) | **success** |
| `tsf/edit-session-hresult` (D) | [46298114287](https://github.com/takomitkm/weasel-0.17.4fix-AIGC/actions/runs/46298114287) | **success** |
| `ipc/recovery-design` (E) | — docs only, no code to build | n/a |
| `installer/verify-scenarios` (F) | [46295189641](https://github.com/takomitkm/weasel-0.17.4fix-AIGC/actions/runs/46295189641) | **success** |

Earlier runs documented for honesty (all caught-and-fixed, each fix is a
commit on the record):

- 46292406896 / 46292864557 — lint: clang-format violations + a re-assembled
  test file missing explicit includes → `9168f5e`, `b9e3e7d`.
- 46294199241 / 46295616455 — build: `EditSession.cpp` used unqualified
  `IpcFaultCategory`/`ReportIpcFault` outside `namespace weasel` (ARM compile
  C2653) → qualified in the reporter fix, formatted in `d196871`.
- 46296541532 (B) — runtime test failure: the #1985 transplant had silently
  reverted #1983's `94df5cc` by carrying #1985's old per-field `test_4`
  (`ctx.cand.length/.0/.1` keys are not read, and with error propagation they
  now fail the response); restored the serialized-archive form → `e72d1cb`.
  Same transplant regression fixed on C/D (`319e283`, `92c10b8`).
- 46297516151 (C) / 46297446022 (D) — build: MSVC C3493, a constexpr local
  used in a captureless burst lambda → explicit capture → `0234b6a`, `64e2ca3`.

The compiler/runtime error classes these runs exposed are exactly what a
local-build-only discipline would have shipped silently — CI-first is the
policy this task ran under (local machine writes code; CI builds and runs).

## 8. Unresolved problems

- **D7/D8** (silent server-side truncation; stale body after a 4-byte message)
  are documented, not fixed — both are wire-protocol edge cases; fixes belong
  with the recovery module so the failure is *counted* before behaviour changes.
- TSF-host scenarios (COM failure, re-entry) remain unverified without a VM.
- The recovery module (PR E) is design-only pending review.
- #1914 stays open (not mine to close/modify); if it lands first, PR E's
  implementation should rebase onto its primitives.

## 9. Risks and compatibility

- **Old client + new server**: unaffected (unknown `protocol.*` keys ignored —
  verified against upstream dispatch code).
- **New client + old server**: `Missing` header → payload still parsed; one
  rate-limited warning per process. This is the dominant real-world pairing.
- **New client + future server**: payload refused before deserialization —
  stricter than #1985's diagnose-only behaviour, chosen because the PR A/B/C
  machinery makes "refuse" diagnosable and safe, while "parse anyway" against
  an unknown dialect is neither. Trade-off documented in the PR B draft.
- **Malformed version now refuses the response** (was: parse + warn). This is a
  deliberate semantic change; the test expectation was updated with the policy,
  not to mask a defect.
- The installer script phases run only on disposable GitHub Actions runners
  (the script self-checks `GITHUB_ACTIONS == 'true'`).

## 10. Follow-up recommendations

1. Review PR E's design; implement the recovery module on top of #1914 (or the
   gate, whichever lands first).
2. Fix D7/D8 inside the recovery module (count-then-act).
3. Schedule the VM session (school machine or any Windows VM) for the marked
   NOT VERIFIED rows: TSF COM-failure injection, TSF re-entry, AV lock,
   power loss, ARM64 mix, genuine old-release upgrade, recovery soak.
4. When the stack is approved upstream, merge A first; B/C/D rebase cleanly by
   construction.

## 11. Evidence table

| Requirement | Change location | Test | Test result | Evidence |
|---|---|---|---|---|
| Deserialize failure propagates (task §2) | `Deserializer.h` Store→bool; `ContextUpdater.cpp` `_StoreCand`; `Styler.cpp`; `ResponseParser.cpp` Feed/operator() | 7 PR A cases | CI (§7 row A) | fork run + commit `fafc159` |
| Failed line stops later business processing | `ResponseParser.cpp` operator() | `failed_line_stops_processing_and_keeps_valid_prefix` | CI (§7 row A) | fork run |
| Valid state survives a failed response | per-line temp-copy in `_StoreCand`/`Styler::Store` | `truncated_*_keeps_*` cases | CI (§7 row A) | fork run |
| Recovery after failed response | statelessness of parser/targets | `parser_processes_next_valid_response_after_failure` | CI (§7 row A) | fork run |
| Version check precedes payload (task §3) | `ResponseParser.cpp` two-phase operator() + `_ProtocolAllowsPayload` | 6 gating cases (unsupported/malformed/empty/truncated/post-action) | CI (§7 row B) | fork run + commit `d8adda1` |
| Old client keeps working against new header | upstream dispatch ignores unregistered keys | `handshake_line_does_not_disturb_action_parsing` (#1985) | CI (§7 row B) | code evidence in audit §3 |
| New client works against old server | `Missing` state parses | `repeated_responses_classify_independently` (first/third) | CI (§7 row B) | fork run |
| Unified fault report (task §4) | `include/IpcFaultReporter.h` + 8 wiring sites | 5 reporter cases incl. thread-safety | CI (§7 row C) | fork run + commit `ae068eb` |
| bad_alloc ≠ deserialize error | granular catches | category split asserted in reporter tests | CI (§7 row C) | fork run |
| TSF boundary HRESULT (task §5) | `WeaselTSF/EditSession.cpp` S_OK/E_FAIL | contract verified vs Microsoft Learn; seam recovery test | CI (§7 row D); TSF-host rows NOT VERIFIED | fork run + commit `4d414ee` |
| Recovery design (task §6) | `docs/ipc-recovery-design.md` | review deliverable (no code) | NOT IMPLEMENTED by design | PR E draft |
| Installer scenarios (task §7) | `test/TestWeaselHalfInstall.ps1` phases 6/7/9 | CI installer suite | CI (§7 row F) | fork run + commit `b8e3fb9` |
| VM-only scenarios | — | — | NOT VERIFIED (listed §5) | — |
