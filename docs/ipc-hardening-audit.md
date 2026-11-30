# IPC Hardening Audit (2026-11-30)

Baseline: `rime/weasel` master `78ca35b4d2bacd8066ac4379b8ba5b2182b5ada7`.
PR branches referenced by head SHA (all verified against the fork
`takomitkm/weasel-0.17.4fix-AIGC`):

| PR | State | Head | Base | Own commits |
|---|---|---|---|---|
| #1983 (exception isolation) | closed 2026-11-28, unmerged (closed by author) | `a76a864` | `f96ed24` | 8 |
| #1985 (protocol handshake) | closed 2026-11-28, unmerged (closed by author) | `0bdfe2b` | `f96ed24` | 7 |
| #1984 (anti half-install) | closed 2026-11-28, unmerged (closed by author) | `1a30f34` | `f96ed24` | 8 |
| #1914 (bounded wait, tray thread) | **open**, author Wujidadi | `5e940e6` | `f96ed24` | 6 |

None of the four is in upstream master. Upstream moved 3 commits past the
common base `f96ed24` (`d806ebe`, `1c67188`, `78ca35b`) touching only
`WeaselUI/*` and `get-rime.ps1`, so rebasing any of the branches onto master
is conflict-free by file overlap.

## 1. Wire protocol and call chain (verified in code)

Wire format of one IPC response (message-mode named pipe):

```
[result: DWORD][header "action=...\n"][body lines "key=value\n"...][".\n"]
```

Server side (WeaselServer.exe):

1. `PipeServer::_ProcessPipeThread` (`WeaselIPCServer/WeaselServerImpl.cpp:444`)
   loops `_Receive` → `handler(msg, resp)`; on any exception it kills the pipe
   (`_FinalizePipe`) and the thread exits — one bad client connection costs
   the whole per-connection thread, the listener keeps accepting.
2. `ServerImpl::Run` listener (`WeaselIPCServer/WeaselServerImpl.cpp:190`)
   wraps `HandlePipeMessage` in `std::lock_guard(g_api_mutex)` — all requests
   serialized behind one mutex on one listener thread.
3. Request handlers build the response through the `EatLine` callback
   (`WeaselIPCServer/WeaselServerImpl.cpp:237`): `*channel << msg` accumulates
   into the server channel's send buffer.
4. `RimeWithWeaselHandler::_Respond` (`RimeWithWeasel/RimeWithWeasel.cpp:748`)
   builds `commit=`/`status.*=`/`ctx.*`/`ctx.cand=<boost archive>`/`config.*`/
   `style=<boost archive>` lines, appends `"."`, eats header then body.
   Boost `text_woarchive` serializes `CandidateInfo` and `UIStyle` **on the
   server**; on `style` it only resends when `__synced` is false.
5. The handler returns the result DWORD; `PipeChannel::_Send`
   (`include/PipeChannel.h:151`) writes `[DWORD][body]` as ONE message,
   clamping `data_sz` to `buff_size` (64 KB default) — **silent truncation**
   if the body overflows (no error, no `"."` terminator).

Client side (in-host weasel.dll / .ime):

1. `ClientImpl::_SendMessage` (`WeaselIPC/WeaselClientImpl.cpp:193`) →
   `PipeChannel::Transact` (`include/PipeChannel.h:120`): `_Ensure` → `_Send`
   → `_ReceiveResponse`. `_Send` retries once after `_Reconnect`.
2. `PipeChannelBase::_Receive` (`WeaselIPC/PipeChannel.cpp:88`): first
   `ReadFile` takes the 4-byte result; `ERROR_MORE_DATA` triggers a second
   `ReadFile` of the remainder into the channel buffer. **If the whole message
   is exactly 4 bytes (no body) the body buffer is left stale** — the client
   then hands stale bytes to the parser if `GetResponseData` is called.
3. `ClientImpl::GetResponseData` (`WeaselIPC/WeaselClientImpl.cpp:177`) →
   `PipeChannel::HandleResponseData` (`include/PipeChannel.h:139`): calls the
   handler on the receive buffer; pipe errors were thrown as `DWORD` before
   #1983, landing in `_SendMessage`'s `catch (DWORD)` which **returns 0 with
   no diagnostics**.
4. TSF: `WeaselTSF::DoEditSession` (`WeaselTSF/EditSession.cpp:6`) constructs
   a `ResponseParser` writing into: `commit` (local), `context` (local shared
   ptr), `&_status` (**live TSF member**), `config` (local),
   `&_cand->style()` (**live UIStyle of the candidate window**).
5. `ResponseParser::operator()` (`WeaselIPC/ResponseParser.cpp:21`) feeds
   lines to `Feed` (`:38`), which splits `key=value`, maps `key[0]` to a
   deserializer registered by `ActionLoader` (`WeaselIPC/Deserializer.cpp:18`,
   `ActionLoader.cpp:18` splits the `action=` header) and dispatches
   `Store(key, value)`.

Registered deserializers: `action` ActionLoader, `commit` Committer,
`ctx` ContextUpdater, `status` StatusUpdater, `config` Configurator,
`style` Styler. Only `ctx.cand` and `style` values go through boost
`text_wiarchive` — those are the only deserialization paths that can throw
mid-write.

## 2. Exception capture points and their return values

### Upstream master (nothing merged)

| Site | Behavior | Returns | Swallowed? |
|---|---|---|---|
| `Deserializer.h:7-16` `TryDeserialize` | catches `archive_exception`, **shows modal `MessageBoxA`** on the TSF thread | `void` | yes — and blocks the host UI (#1949 class bug) |
| `ContextUpdater::_StoreCand` (`ContextUpdater.cpp:71-85`) | none; deserializes **directly into live `p_context->cinfo`**, then unescapes candies of a possibly half-written object | `void` | n/a — exceptions propagate to the TSF callback |
| `Styler::Store` (`Styler.cpp:11-21`) | none; deserializes **directly into live `*p_style`** | `void` | n/a — exceptions propagate |
| `WeaselClientImpl::_SendMessage` (`WeaselClientImpl.cpp:196-201`) | `catch (DWORD)` | `0` | yes — pipe errors leave zero trace |
| `PipeServer::_ProcessPipeThread` (`WeaselServerImpl.cpp:444-455`) | `catch (...)` → finalize pipe | thread exit | by design (connection-scoped) |
| `WeaselTSF::DoEditSession` (`EditSession.cpp:6-70`) | **no catch**; any parser/COM exception escapes into msctf → host crash 0xc000041d | `TRUE` (1) — a valid-but-wrong HRESULT (not `S_OK`) | n/a |

### #1983 head (`a76a864`) — what it already fixed, what it missed

| Site | Behavior | Returns | Still missing |
|---|---|---|---|
| `Deserializer.h` `TryDeserialize` | catches `...`, `OutputDebugStringW`, reports | `bool` | still no classification (bad_alloc == any other failure) |
| `_StoreCand` | temp-copy transaction: deserialize into `CandidateInfo temp`, commit on success only | **`void`** — failure invisible to the parser | the response is still reported as success upward |
| `Styler::Store` | same temp-copy transaction | **`void`** | same |
| `HandleResponseData` (`PipeChannel.h:142-153`) | `try/catch(...)` around handler | `false` on throw | no classification; ODS only |
| `DoEditSession` | whole body wrapped in `try/catch(...)`, honest comment that this is **not** a rollback | **`TRUE` in both paths** | not an HRESULT; status/live-style side effects before the throw are kept |

### #1985 head (`0bdfe2b`) — what it already fixed, what it missed

- `WEASEL_IPC_PROTOCOL_VERSION 1` in `include/WeaselIPC.h:25`.
- Server prepends `protocol.version=<n>` to the response header
  (`RimeWithWeasel.cpp:923-930`), plus a registry marker
  `HKCU\Software\Rime\Weasel\IpcProtocolVersion` (`WeaselServerApp.cpp:21+`).
- Client: `ProtocolVersionState { Missing, Valid, Invalid }`
  (`include/ResponseParser.h`), strict decimal validation (digits only,
  `ERANGE`, `INT_MAX` cap) in `Feed`, thread-safe one-shot warnings
  (`std::atomic<bool>` + `exchange`) in `_ReportProtocolVersion`.
- **The check runs after `_Parse` completes** (`operator()` → `_Parse` →
  `_ReportProtocolVersion`): by the time a mismatch is reported, every
  business line — including `ctx.cand` and `style` boost archives — has
  already been deserialized. It is diagnostics-only; it never gates parsing.
- The version line is recognized **anywhere** in the stream (`Feed` prefix
  match), not just as the first header line.

## 3. Compatibility facts (verified, not guessed)

- **Old client + new server**: upstream `Feed` maps `key[0]` to registered
  deserializers; `protocol` is not registered, so `protocol.version=1` is
  dropped (`ResponseParser.cpp:59-64`). Old clients keep working. ✓ (this is
  also why #1985's server header is safe)
- **New client + old server**: no version line → `Missing`. #1985 logs once
  and parses anyway. The dominant real-world pairing until servers upgrade.
- **`action=` header unchanged** in both directions, so activation of
  `ctx`/`style` deserializers is orthogonal to the handshake.

## 4. Transaction inventory

| Operation | Transactional? | Evidence |
|---|---|---|
| `ctx.cand` deserialize (master) | no — in-place into live cinfo, partial write possible | `ContextUpdater.cpp:73-77` |
| `ctx.cand` deserialize (#1983) | per-line yes (temp copy) | `ContextUpdater.cpp` `_StoreCand` |
| `style` deserialize (master / #1983) | no / per-line yes | `Styler.cpp:16-20` / temp copy |
| `status.*`, `config.*`, `commit`, `ctx.preedit` | trivially atomic field writes | plain assignments |
| Whole-response commit | **no** — `DoEditSession` publishes context only when `ok`, but `_status` and `_cand->style()` are updated live during parsing regardless of the final result | `EditSession.cpp:11-12, 19-23` |
| Pipe reconnection (`_Send` catch → `_Reconnect` → retry once) | no state to roll back, but a mid-transaction reconnect can re-send a partially written message | `include/PipeChannel.h:168-173` |
| TSF side effects inside `DoEditSession` (start/EndComposition, InsertText, language bar) | **not** transactional; #1983's catch leaves them as-is by explicit comment | `EditSession.cpp:74-87` |

## 5. Current test coverage

`test/TestResponseParser/TestResponseParser.cpp` (boost lightweight_test,
`_tmain` entry, run in fork CI since #1983's `7d3a579`):

- #1983 head, 10 cases: 4 protocol smoke cases (`test_1..4`), plus
  `try_deserialize_reports_failure_without_transaction`,
  `malformed_ctx_cand_keeps_previous_cinfo`,
  `malformed_style_keeps_previous_values`,
  `transactional_store_publishes_valid_archive`,
  `pipe_channel_swallows_handler_exception`,
  `truncated_candidate_transaction_commits_nothing`.
- #1985 head adds 10: `protocol_version_line_is_parsed`,
  `protocol_version_reported_verbatim`,
  `absent_protocol_version_is_minus_one`,
  `malformed_protocol_version_is_invalid`,
  `non_decimal_protocol_version_is_absent`,
  `out_of_range_protocol_version_is_absent`,
  `handshake_line_does_not_disturb_action_parsing`,
  `truncated_response_keeps_protocol_version`,
  `truncation_before_version_line_is_distinguished`,
  `repeated_responses_classify_independently`.
- The two branches renamed their cases to avoid a `test_10` collision;
  a scratch merge of both heads built and ran clean
  (fork run 45086048706, 2026-11-23).
- Installer: `test/TestWeaselHalfInstall.ps1` (269 lines, #1984) drives the
  NSIS binary through stop/replace/abort phases; fork CI gained an 8-line
  installer test step (`1a30f34`).
- **No coverage exists for**: error propagation into `operator()`'s result
  (because it doesn't exist yet), version-gated payload suppression,
  mixed valid/invalid single responses, recovery after a failed response,
  `DoEditSession` HRESULT semantics, TSF re-entry after an exception,
  oversized/truncated pipe bodies, stale-body-after-4-byte-message.

## 6. Defect list (with evidence)

| # | Severity | Defect | Evidence (master unless noted) |
|---|---|---|---|
| D1 | P0 | Deserialize failure not propagated: `_StoreCand`/`Styler::Store` return `void` even on #1983's head; parser and `DoEditSession` report success | `ContextUpdater.cpp:71+`, `Styler.cpp:11+`, `ResponseParser.cpp:21-36` |
| D2 | P0 | Version check is post-parse and diagnostic-only; business payload fully deserialized before mismatch is reported | #1985 `ResponseParser.cpp` `operator()` order |
| D3 | P1 | Modal `MessageBoxA` inside `TryDeserialize` on the host thread (fixed on #1983 head only, not upstream) | `Deserializer.h:14` |
| D4 | P1 | No exception boundary in `DoEditSession` upstream → host crash 0xc000041d; on #1983 head the catch returns `TRUE`, not an HRESULT, and makes no attempt to resync state | `EditSession.cpp:6-70` / #1983 head `EditSession.cpp:74-87` |
| D5 | P1 | Diagnostics are 5+ ad-hoc `OutputDebugStringW` sites with no classification, rate limiting, or bad_alloc distinction | grep on #1983/#1985 heads: `ContextUpdater.cpp:88`, `Deserializer.h:23`, `Styler.cpp:28`, `EditSession.cpp:83`, `PipeChannel.h:152`, `ResponseParser.cpp:76-90` |
| D6 | P1 | Pipe errors swallowed silently: `catch (DWORD)` → `return 0` with no trace | `WeaselClientImpl.cpp:196-201` |
| D7 | P2 | Server-side silent truncation of oversized response bodies (clamp to `buff_size`, no error) | `include/PipeChannel.h:164-166` |
| D8 | P2 | Stale body buffer parsed when the pipe message is exactly 4 bytes (no ERROR_MORE_DATA → buffer not refreshed) | `PipeChannel.cpp:88-105` vs `HandleResponseData` |
| D9 | P2 | No recovery state machine: a dead/stuck server is re-detected per request; no failure counting, no backoff, all retry logic inline in `_Send` | `include/PipeChannel.h:151-175` |
| D10 | P2 | Installer half-install protection not upstream; scenario coverage limited to what `TestWeaselHalfInstall.ps1` automates (no VM-grade scenarios: AV-locked DLL, power loss mid-copy, ARM64 mix) | #1984 `output/install.nsi`, `test/TestWeaselHalfInstall.ps1` |

## 7. What each planned PR must therefore do

- **PR A (P0, from #1983)**: make `Store` report failure, `Feed` stop
  dispatching on failure, `operator()` reflect deserialize failures in its
  result; keep per-line temp-copy transactions; add mixed/truncation/recovery
  tests.
- **PR B (P0, from #1985)**: move the version gate ahead of payload
  dispatch — header phase validates `protocol.version` before any business
  line is fed; add `Unsupported`/`Truncated` states; compatibility matrix
  tests; server unchanged (already sends the header first).
- **PR C (P1)**: one fault-reporting module (category, site, rate limit,
  thread-safe, no-throw) replacing the scattered ODS calls; classify
  `std::bad_alloc` separately from archive errors and pipe errors.
- **PR D (P1)**: `DoEditSession` returns proper HRESULTs and documents/resyncs
  what the catch leaves behind; injectable-failure tests at the parser and
  handler seams.
- **PR E (P2)**: independent lifecycle/recovery state machine consuming
  #1914's bounded-wait primitives (client timeouts already exist there:
  `kClientIoTimeoutMs=500`, `kClientFocusTimeoutMs=25`, OVERLAPPED
  `_WaitIo`); no circuit-breaker logic inside the parser.
- **PR F (P2)**: extend #1984's installer test with the scenarios CI cannot
  fake, marked explicitly as requiring a Windows VM / school machine run.
