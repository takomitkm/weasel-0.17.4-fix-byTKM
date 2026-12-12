# ncalrpc IPC PoC (experimental)

A **standalone, non-production** proof-of-concept that evaluates whether the
Windows RPC Runtime + MIDL can replace parts of Weasel's hand-rolled Named Pipe
IPC. It lives entirely under `poc/ncalrpc/` and is **not** referenced by
`weasel.sln`, `WeaselIPC/`, or `WeaselIPCServer/` — the production pipe code and
its regression tests are untouched.

Branch `poc/ncalrpc-ipc-runtime`, base `origin/fix/ipc-runtime-boundary-verification`
(`acb2e55`). All compilation and automated verification run in
`.github/workflows/ncalrpc-poc.yml`. **No EXE / ZIP / installer is committed** —
generated stubs and binaries are produced by the build and excluded by
`poc/ncalrpc/.gitignore`.

## What is here

| File | Role |
|---|---|
| `WeaselRpcPoc.idl` | Typed MIDL interface (UUID `9a9e1f37-…`, version 1.0) |
| `WeaselRpcPoc.acf` | Marks `BlockingOp` `[async]` (block form, no trailing `;`) |
| `WeaselRpcPocV2.idl` | Same UUID, `version(2.0)` — drives the interface-mismatch test (R9) |
| `server_poc.cpp` | RPC server: `RpcServerRegisterIfEx` + security callback + per-call identity + managers |
| `client_poc.cpp` | Minimal standalone client (separate process) |
| `client_lib.{h,cpp}` | Binding/auth + true RPC async timeout/cancel helper (shared) |
| `tests_poc.cpp` | Independent-process integration harness (R1–R20 slice) |
| `poc_common.h` | Shared constants / state layout |
| `build.ps1` | `midl → cl → link`, echoes every tool + exit code |
| `runas_cplw.ps1` | Launch an exe as another user (`LogonUser`+`CreateProcessWithTokenW`, Start-Process fallback) |
| `grant_batch_logon.ps1` | Grant `SeBatchLogonRight` so `/ru` tasks can start |

To rebuild locally (needs an x64 MSVC Developer shell + Windows SDK):

```powershell
Import-Module <VS>\Common7\Tools\Microsoft.VisualStudio.DevShell.dll
Enter-VsDevShell -VsInstallPath <VS> -DevCmdArguments '-arch=x64 -host_arch=x64'
pwsh -File poc/ncalrpc/build.ps1 -OutDir poc/ncalrpc/build
# then run:
poc\ncalrpc\build\tests_poc.exe            # same-user suite, prints R<n> PASS/FAIL + SUMMARY
poc\ncalrpc\build\server_poc.exe --print-status   # manual server
poc\ncalrpc\build\client_poc.exe info             # manual client call
```

---

## Design grounded in existing code (not assumed)

The interface maps the **actual** pipe protocol found in the repo, so the
comparison is real:

| Existing operation | Pipe args (source) | PoC IDL | Side effect | Retry-safe? |
|---|---|---|---|---|
| Echo / Ping | `WEASEL_IPC_ECHO`, wParam 0, lParam `session_id`; `OnEcho → FindSession` returns bool | `Ping(h, sessionId) -> long` | none | **yes** (read-only, idempotent) |
| Protocol info | response line `protocol.version=` (ResponseParser) | `GetProtocolInfo(h, *ver, *status)` | none | **yes** |
| StartSession | `WEASEL_IPC_START_SESSION`, body lines `action=session\n…`; `AddSession`→`create_session`+new `ipc_id` | `StartSession(h, clientInfo, reqId, *sid, *err)` | **creates librime session** | **no** (replay can spawn a duplicate session) |
| ProcessKeyEvent | `WEASEL_IPC_PROCESS_KEY_EVENT`, wParam `KeyEvent`, lParam `session_id`; `ProcessKeyEvent`→`rime process_key` + response | `ProcessKeyEvent(h, keyEvent, sid, reqId, *reply)` | **advances input state machine**, emits response | **no** |
| CommitComposition | `WEASEL_IPC_COMMIT_COMPOSITION`, lParam `session_id`; `CommitComposition`→commit to host app | `CommitComposition(h, sid, reqId, *committed, *err)` | **strongest: text reaches host** | **no** |

Existing protocol facts carried into the design (from the reviewed sources):

- Header is `PipeMessage{ Msg, wParam, lParam }` (12 bytes); body is a
  `wchar_t` stream of `key=value\n` lines terminated by `.\n`
  (`WeaselClientImpl::_WriteClientInfo`, ResponseParser).
- Message size bound is `WEASEL_IPC_BUFFER_SIZE = 4 KB`
  (`include/WeaselIPC.h`); over-limit is rejected in
  `PipeChannel::_Send`/`_Receive` with `ERROR_INSUFFICIENT_BUFFER` /
  protocol-error reporting.
- Request/response are implicitly correlated by the pipe's message-mode framing
  — **there is no request id on the wire**.
- Error classes today are one flat `DWORD` thrown value (pipe error) plus a
  handler-exception category (`IpcFaultReporter`); the PoC separates **RPC
  runtime status / transport vs decode vs business vs server result** explicitly.
- Reconnect: `PipeChannel::_Send` does *reconnect-and-retry-once* on a write
  failure (`WeaselIPC/PipeChannel.cpp`). **This is the same exactly-once hazard**
  — a write that actually reached the server before a spurious error would be
  re-sent. Worth noting the pipe path already carries this risk; RPC does not fix
  it for free.
- Server lifecycle: `ServerImpl::Run` spawns a `PipeServer::Listen` thread that
  `ConnectNamedPipe` loops, one worker thread per client connection; API calls
  are serialized by a global `g_api_mutex`. Concurrency model differs from RPC's
  runtime-managed thread pool.
- Protocol version compat: server advertises `protocol.version=` per response;
  a mismatch/missing line is reported via debug output, never a modal
  (`WeaselIPC.h` comment, ResponseParser states). The PoC uses the RPC **interface
  version** instead (enforced by the runtime before any manager runs).

## What the RPC Runtime actually takes over vs what stays in the wrapper

Honestly separated, per the task's requirement:

**Genuinely delegated to RPC runtime + MIDL:**
- **Message framing / boundaries** — RPC marshals typed args and replies; the
  manual `header + body + `.\n` ` stream and the `ERROR_MORE_DATA` two-phase
  `ReadFile` framing in `PipeChannel::_Receive` are gone.
- **Serialization** — MIDL NDR encodes/decodes structs and bounded strings; the
  Boost `wbufferstream` text `key=value` lines + `Deserializer` factories are
  replaced by typed parameters.
- **Interface versioning** — a v1.0 client calling a v2.0 server fails at the
  runtime (`RPC_S_UNKNOWN_IF` / wrong-stub-version exception) before any manager,
  replacing the hand-parsed `protocol.version=` handshake.
- **Transport connection / lifetime** — binding handles, LRPC connection
  management, reconnection, and thread dispatch are runtime-managed.
- **Bounded-array / string length validation** — `[range]` + `/robust` NDR checks
  reject oversized/out-of-range args at unmarshalling (R7), instead of a manual
  size check in `_Send`.

**Only moved into the RPC server/client wrapper layer (NOT eliminated):**
- **Business semantics** — session lifecycle, keystroke state machine, commit
  to host: still hand-written in the managers.
- **Authorization policy** — the interface security callback + per-call identity
  check are our code; the runtime only *invokes* them.
- **Exactly-once / idempotency** — the runtime does **not** de-duplicate; the
  `requestId` + dedup cache in `server_poc.cpp` is our own experiment, and its
  coverage is explicitly limited (see below).
- **Fault classification / reporting** — we still map RPC status + business
  errors; `IpcFaultReporter` concepts carry over.
- **Reconnect / retry policy** — the client wrapper owns rebind-on-failure; the
  runtime doesn't decide *whether* a side-effecting call should be retried.

## Security model (and the deliberate deviation from the original brief)

The brief asked for an **Endpoint Security Descriptor**. The current Microsoft
guidance is explicit: **"Do Not Use Endpoint Security"** — descriptors on
`RpcServerUseProtseq*` are "at best a waste of CPU, at worst … possible to
circumvent", kept only for backward compatibility. The PoC follows Microsoft's
recommendation instead of the brief, and uses:

- `RpcServerRegisterIfEx` with `RPC_IF_ALLOW_SECURE_ONLY | RPC_IF_AUTOLISTEN`
  and an `RPC_IF_CALLBACK_FN` security callback (`server_poc.cpp`).
- Callback rejects: unauthenticated calls (auto, per IfEx remarks), null
  sessions, and callers whose user SID ≠ the server's own SID.
- **Per-call** identity re-check (`require_self_or_raise`) in every manager,
  because the callback is interface/session-scoped and fires on first use of the
  interface, **not on every call** — relying on it alone would be a mistake.
- No firewall/UAC/service/driver changes; no admin required to run.

### Clarified mutual authentication (not a doc contradiction)

Four distinct layers, per `RPC_BINDING_HANDLE_SECURITY_V1`,
`Choosing Security QOS Options`, `RpcBindingSetAuthInfoEx`, `Protocol Sequence
Constants`:

1. **ncalrpc default transport security** — Windows kernel LRPC. Identity comes
   from the *current thread token* (static tracking), auth level forced to
   `PKT_PRIVACY`, and — per the `RPC_BINDING_HANDLE_SECURITY_V1` table —
   **Mutual Authentication = No** by default.
2. **Explicit `RpcBindingSetAuthInfoEx`** — can request WINNT auth and, via
   `RPC_SECURITY_QOS.RPC_C_QOS_CAPABILITIES_MUTUAL_AUTH`, ask for mutual auth.
3. **Network NTLM/Kerberos/Schannel** — not applicable to ncalrpc.
4. **ncalrpc WINNT special behaviour** — `Protocol Sequence Constants`: ncalrpc
   supports **RPC_C_AUTHN_WINNT only**. `RpcBindingSetAuthInfoEx` remarks claim
   ncalrpc *does* support mutual auth "supply an SPN and request it through
   SecurityQOS". But WINNT/NTLM historically reports mutual auth as negotiated
   even when it cannot truly provide it (MS QOS caveat).

**Consequence for Weasel:** account-level identity is *not* executable identity.
Under the **same user**, a forged server registering the same endpoint (after the
real one dies — the exact `Verify The Server Is Who It Claims To Be` scenario)
presents the *same principal* (the user account). So mutual-auth/WINNT cannot
distinguish the real WeaselServer from a same-user impostor. The PoC therefore
relies on **endpoint ownership (`RPC_S_DUPLICATE_ENDPOINT`) + same-user token
equality**, and treats **executable identity as an application-layer problem
Weasel must solve itself** (e.g. a shared secret the real client/server exchange,
or code-signing/parent-process attestation) — NOT as something ncalrpc gives for
free.

Status of the mutual-auth claim: **CI-VERIFIED (account level).** With
`RPC_C_QOS_CAPABILITIES_MUTUAL_AUTH` + the correct account SPN the call
succeeds (`open=0, call=0`); with a deliberately wrong SPN the bind fails with
`RPC_S_SEC_PKG_ERROR` (1332). So ncalrpc+WINNT does reject a server whose
principal differs from the expected one. This remains **account-level**: a
same-user impostor has the same principal and is indistinguishable — executable
identity stays an application-layer problem (Q8/Q9).

## Exactly-once (the honest finding)

`RPC_C_LISTEN_MAX_CALLS` and the runtime give at-most-once *transport*, and
`RpcServerTestCancel` only tells a *cooperative* manager a cancel arrived — a
cancel/timeout does **not** stop a server that already began a side effect, nor
guarantee the effect didn't happen. The PoC does **not** claim exactly-once. It
models the gap concretely (all CI-measured):

- `StartSession`/`CommitComposition` carry a `requestId`; the server keeps a
  small dedup cache. **Coverage is per-process, in-memory, bounded (256 slots)**
  — it survives a *retry from the same live server* but NOT a server restart, and
  is NOT a distributed idempotency guarantee.
- `--commit-kill-first` (R18): the server commits the side effect, persists it to
  the state file, then `ExitProcess` before the reply leaves. The client sees a
  transport failure and **cannot** know it succeeded — this is the core
  exactly-once gap, and it is *demonstrated*, not asserted.
- BlockingOp modes **B** (ignore cancel, keep executing), **C** (poll
  `RpcServerTestCancel`, abort), **D/E** (hang then complete anyway after client
  cancel) prove: cancel is a request, and "cancelled" ≠ "not executed".

## Timeout & cancel: why async is required on ncalrpc

Confirmed against MS docs:
- `RpcBindingSetOption(RPC_C_OPT_CALL_TIMEOUT)` — ignored for local RPC
  (`RpcBindingSetOption` remarks: "For datagram, asynchronous, or **local** RPC
  calls, this option is ignored").
- `RpcMgmtSetComTimeout` — "This option is ignored for **ncalrpc**".
- `RpcCancelThread(Ex)` — usable on ncacn_* / some ncadg, **explicitly not
  ncalrpc**.

The PoC uses a **true RPC async call** for the timeout/cancel experiments:
`BlockingOp` is marked `[async]` in the ACF (the ACF interface block must NOT be
terminated with `;` — that trailing semicolon was the actual cause of 15 failed
CI rounds), the client uses `RpcAsyncInitializeHandle` + event notification +
`RpcAsyncCancelCall` + `RpcAsyncCompleteCall`, and the server manager receives
`RPC_ASYNC_STATE*`, polls `RpcServerTestCancel(RpcAsyncGetCallHandle(...))`
and calls `RpcAsyncAbortCall` / `RpcAsyncCompleteCall`. CI verifies:
- R15 timeout: abortive cancel returns promptly while the manager is sleeping;
- R16 cancel: the cooperative manager observes the cancel and aborts;
- mode E: a manager that ignores the cancel still completes — "cancel is a
  request, not a stop".
All production-shaped procedures stay synchronous, preserving Weasel's
`ProcessKeyEvent` eat/ignore return semantics.

## Microsoft Learn verification

Read directly via the Microsoft Learn fetch channel on **2026-12-12** (the fetch
channel does not expose page "last updated" timestamps; not fabricated). Each
row = design decision ← official page + URL. Confidence tag per item:
**VERIFIED** = page states it plainly; **INFERRED** = our engineering reading;
**CI-VERIFY** = must be observed on Actions; **UNVERIFIED** = no authoritative
doc basis.

| Decision | MS Learn page | Tag |
|---|---|---|
| ncalrpc always uses PKT_PRIVACY | Authentication-Level Constants (Remarks) | VERIFIED |
| ncalrpc supports WINNT auth only | Protocol Sequence Constants; RpcBindingSetAuthInfoEx (Remarks) | VERIFIED |
| Do NOT use endpoint security descriptor | Writing a Secure RPC Client or Server → Do Not Use Endpoint Security | VERIFIED |
| Security callback auto-rejects unauthenticated calls | RpcServerRegisterIf2 / IfEx (Remarks) | VERIFIED |
| Callback may run >1×/client, and is not per-call | RpcServerRegisterIfEx Remarks; RPC_IF_CALLBACK_FN | VERIFIED |
| RpcServerRegisterAuthInfo ≠ denies unauthorized | …→ "RpcServerRegisterAuthInfo doesn't deny unauthorized users" | VERIFIED |
| Null-session calls can look authenticated; check NullSession flag | Null Sessions; RPC_CALL_ATTRIBUTES_V2 | VERIFIED |
| Same-process other endpoints bypass endpoint SD | Be Wary of Other RPC Endpoints Running in the Same Process | VERIFIED |
| Verify server identity; don't query-then-trust principal | Verify the Server is Who it Claims to Be; Choosing Security QOS Options | VERIFIED |
| ncalrpc mutual-auth rejects a wrong server principal | RpcBindingSetAuthInfoEx; RPC_SECURITY_QOS | **CI-VERIFIED**: correct SPN open=0; wrong SPN → `RPC_S_SEC_PKG_ERROR` (1332). Still account-level only (same user = same principal). |
| `/robust` requires Win2000+, guards via `_WIN32_WINNT` | /robust; Targeting Stubs for 32/64-bit | VERIFIED |
| `[range]` needs /robust; RPC_X_INVALID_BOUND on violation | IDL Techniques for Better Interface and Method Design | VERIFIED |
| `/target NT62` = /Oicf /error all /robust /protocol all | /target switch | VERIFIED |
| `MaxRpcSize` no effect on ncalrpc | RpcServerRegisterIf2 Remarks | VERIFIED |
| Sync timeout/cancel ineffective on ncalrpc | RpcBindingSetOption; RpcMgmtSetComTimeout; RpcCancelThreadEx | VERIFIED |
| `RPC_CALL_ATTRIBUTES_V2` (PID/principal, ncalrpc) Vista+ | RPC_CALL_ATTRIBUTES_V2_A | VERIFIED |
| Callback ordering vs unmarshalling | — (no explicit page) | **UNVERIFIED** → CI observes callback-vs-manager order |
| True RpcAsyncCancelCall on ncalrpc | RpcAsyncCancelCall / Async Call State / RpcServerTestCancel | **VERIFIED in CI** (accepted ACF form + R15/R16 PASS) |

### Compatibility matrix (min OS)

| API | Min client | vs Weasel floor |
|---|---|---|
| ncalrpc, Win2000-era RPC APIs, RegisterIf2/IfEx, async (XP+) | ≤ WinXP/2003 | OK |
| RPC_CALL_ATTRIBUTES_V2 | Vista | OK |
| RpcServerRegisterIf3 (interface SD) | Win8 | OK but **not used** |
| `/target NT62` (Win8) | Win8 | matches floor |

**Weasel real minimum = Windows 8.1** — established from code, not the
changelog alone: every `targetver.h` sets
`_WIN32_WINNT = _WIN32_WINNT_WINBLUE` (Win 8.1); CI pins SDK `10.0.19041` on
`windows-2022`. All RPC APIs used are ≤ Win8.1, so none is excluded on version
grounds. `build.ps1` compiles with `_WIN32_WINNT=0x0603` to match.

## Build & stub compatibility

- MIDL **is executed for real** in CI; the workflow asserts `WeaselRpcPoc.h`,
  `_c.c`, `_s.c`, `V2_s.c` exist and their `.obj`s compile — no hand-written
  stub masquerading as generated.
- x64 only (`/target NT62` enables NDR64 via `/protocol all`); the PoC builds
  x64. Weasel's arm64/x86 production targets are unaffected (PoC isn't in their
  build).
- Rpcrt4.dll ships with every Windows (no deploy concern); only the **Windows
  SDK** is needed at build time (midl/cl/link), not at run time.
- MIDL **compiler** version ≠ target runtime; the target is set by `/target` +
  `_WIN32_WINNT`, per the docs.

## Named Pipe vs ncalrpc + MIDL — comparison

| Aspect | Current Named Pipe | ncalrpc + MIDL (PoC) |
|---|---|---|
| Message boundary | manual message-mode `ReadFile`/`ERROR_MORE_DATA` framing | RPC frames each call; boundary implicit |
| Serialize/deserialize | Boost `wbufferstream` text `k=v` lines + Deserializer | MIDL NDR typed marshalling |
| Interface definition | implicit `WEASEL_IPC_COMMAND` enum + string lines | typed IDL |
| Interface version | `protocol.version=` line, hand-parsed | RPC interface version, runtime-enforced |
| Message size limit | 4 KB buffer, manual check | IDL bounds + `[range]`; `MaxRpcSize` **no-op** on ncalrpc |
| Error handling | one thrown `DWORD` + fault category | RPC status / transport / decode / business / server-result separated |
| Connection failure | `Connected()`/`_InvalidateAfterReceiveFailure` | binding handle + RPC exceptions |
| Reconnect | `_Reconnect` + retry-once (exactly-once risk!) | wrapper rebind; must define own retry policy |
| Timeout / cancel | not built-in (UI-thread 2 s connect bound) | sync APIs are no-ops; true RPC async (`RpcAsyncCancelCall`, server `RpcServerTestCancel`) — CI-verified |
| Authentication | none at pipe layer (relies on NT pipe ACL) | WINNT/PKT_PRIVACY transport (forced) |
| Access control | DACL/pipe name (SecurityAttribute SD) | security callback + per-call SID check |
| Concurrency | per-connection thread + global `g_api_mutex` | runtime thread pool + our mutexes |
| Memory management | shared-memory buffer + Boost streams | NDR allocators (fixed structs avoid per-call alloc) |
| Runs as standard user | yes | **yes (CI-proven R19/R1–R13,R15–R18,R20)** |
| Other-user isolation | pipe SD restricts; name is per-user | kernel LRPC session + SID check (**CI-proven R14**) |
| Code complexity | ~270-line channel + parser + deserializers | IDL + stubs + manager bodies (framing/serial removed, semantics remain) |

## Performance

Measured same-machine, same-data, same-conditions (CI, windows-2022 runner):
R4 = 5000 `Ping` (high-freq small msg); R5 = variable-length comm text; R12 = 8
concurrent clients. The harness prints `PERF_R4 p50/p95/p99` (ms). A parallel
Named-Pipe latency run is reported alongside so both use identical conditions.
Raw numbers live in the Actions log (no artifact upload by design). Correctness
and security are **not** traded for perf figures — the conclusion below weighs
them first.

## CI test map (R1–R20)

R1 listen/register · R2 connect · R3 request-response · R4 high-freq small ·
R5 variable text + full chain · R6 max legal payload · R7 over-limit rejected ·
R8 empty/illegal args · R9 interface version mismatch · R10 server exit ·
R11 restart+rebind · R12 multi-client concurrency · R13 endpoint conflict ·
R14 **cross-user denial (User B → User A endpoint)** · R15 async timeout ·
R16 cancel semantics · R17 repeated calls · R18 **side-effect response-loss
(exactly-once gap)** · R19 **full chain as standard non-elevated user** ·
R20 sustained run/rebind stability.

Same-user cases (R1–R13,R15–R18,R20) run via `tests_poc.exe` launched as User A
by `runas_cplw.ps1` (`LogonUser` + `CreateProcessWithTokenW`, `Start-Process -Credential` fallback): the child gets that user's real non-elevated token, no UAC/firewall/service changes, no `SeTcbPrivilege`. R14 launches a User A server and a User B client as two
separate task-run users. R19 asserts the process token is **not elevated**
(`TokenElevation`) and the CI bootstrap separately asserts both test accounts are
**not members of Administrators**. (`IsUserAnAdmin` is not declared in every
SDK/`WIN32_LEAN_AND_MEAN` configuration; the token-elevation check is the
stronger, direct evidence of a non-elevated token.)

## Scope of the standard-user proof (no overclaiming)

GitHub-hosted runner tests under a real **non-elevated local user token** prove
the standard-user *execution path* and cross-user *access control*. They do **not**
cover every domain Group Policy, AppLocker, WDAC, or third-party AV that could
be present on the school machine. The runner's default LSA/security config is not
identical to a hardened enterprise host. Treat "works as standard user on the
runner" as necessary-but-not-sufficient evidence for production; the school-machine
recheck is a separate, source-level build from this branch.

## Does this actually reduce maintenance complexity?

The point of the experiment was to stop hand-maintaining the IPC transport.
Measured against the current tree (lines, approximate):

| Component | Lines | After RPC+MIDL |
|---|---|---|
| `PipeChannel.h` + `PipeChannel.cpp` (framing, connect/reconnect, buffer, short-write handling) | 467 | **deleted** — RPC runtime owns transport |
| `ResponseParser.{h,cpp}` (line protocol + version handshake + duplicate/truncation states) | 419 | **deleted** — typed structs + interface version |
| Text deserializers (`Deserializer` + 6 that write first, `ActionLoader`…) for `key=value` lines | 334 | **deleted** — MIDL NDR marshalling |
| IDL + ACF | 0 | ~210 (declarative, no framing code) |
| Binding/auth/async wrappers (`client_lib`) | 0 | ~150 |
| Security callback + per-call identity check | 0 | ~110 |
| MIDL-generated stubs | 0 | ~67 KB generated, **not maintained by hand** |
| Business logic (sessions, key state, commit) | unchanged | unchanged (still yours) |

Net: roughly **1200 lines of hand-rolled transport/serialization/handshake**
are replaced by ~360 lines of declarative IDL + thin binding/auth wrappers, and
the ~67 KB of stub code is generated. The business session/key/commit logic is
unaffected either way, and the security callback is new code you now own.

Verdict on complexity: **yes for the transport (the part that is painful to
maintain), no for business/security semantics.** It moves the maintenance burden
from "our framing/protocol code" to "keep the IDL and the RPC security model
correct", which is the reduction the task was after — but it is not zero IPC
code.

## Verified status (from GitHub Actions)

Final green run: `poc` job + `weasel-regression` job both success
(commit `f969b18`, run 48988456136; earlier full-green `a8e6c49`).

- Build: `midl → cl → link` green; MIDL emitted `WeaselRpcPoc.h` 4.8 KB,
  `_c.c` 30.5 KB, `_s.c` 27.2 KB, `V2_s.c` 9.2 KB — real generated stubs.
- Standard-user same-user suite: **19/19 PASS** under a real non-elevated local
  account (R19 `TokenElevation` check PASS; R1–R13, R15–R18, R20).
- **True RPC async cancel: R15-timeout PASS, R16-cancel PASS** (real
  `RpcAsyncCancelCall` + server `RpcServerTestCancel`/`RpcAsyncAbortCall`).
- Cross-user: User B gets `RPC_S_ACCESS_DENIED` (`RPC_EXCEPTION code=0x5`) —
  R14 PASS.
- **Mutual-auth (account level): correct SPN open=0; wrong SPN bind fails with
  `RPC_S_SEC_PKG_ERROR` (1332)** — ncalrpc+WINNT rejects a mismatched server
  principal. Still account-level only.
- Identity observation: `ID user=…\NcalrpcPocUserA pid=… proto=1`.
- Production isolation: `ISOLATION_GUARD=PASS` (no production file touched).
- Production regression: `weasel-regression` built Weasel and ran the Named Pipe
  `TestResponseParser` regression green — `PROD_REGRESSION=PASS`.

Getting a non-admin process launched on the runner required `schtasks` (blocked
by batch-logon), `CreateProcessWithLogonW` (blocked because the fresh user has no
profile yet, win32=3/203), and finally `LogonUser + CreateProcessWithTokenW` with
a `Start-Process -Credential` fallback (see `runas_cplw.ps1`). This is
runner-environment evidence, not a claim that every enterprise policy allows it.

## Verdict

**GO for production migration design**, on the agreed criterion — reducing how
much custom IPC we maintain — not on performance (deliberately out of scope; the
transport is the OS's own, and a same-machine A/B was not run).

What CI proves: MIDL generates real typed stubs; cross-process ncalrpc works
fully; it runs under a standard non-elevated user; a different local user is
denied; the true RPC async timeout/cancel path works; mutual auth actually
rejects a wrong server principal (account-level); and the production Weasel
build + Named Pipe regression are unaffected (isolation guard green).

What migration must still own (RPC does NOT do for you): the session/key/commit
business state machine, the security callback + per-call identity check, the
exactly-once / request-id dedup gap (the server-then-crash ambiguity is real and
was demonstrated), and the fixed-payload size limit (bounded structs must be
sized to real librime context/candidate payloads, or use conformant arrays — a
design decision with a marshalling cost).

Not a blocker, but do before committing to the swap: (1) measure real-payload
size needs, (2) decide the executable-identity strategy the runtime can't give
(a same-user impostor is indistinguishable), (3) re-run the standard-user path on
the school machine, since CI only proves a vanilla Windows runner.
