# Weasel IPC comparative audit

Date: 2026-12-07.

Baseline inspected: branch `fix/ipc-evidence-hardening` at HEAD
`daec576eca24fdd6553f155384a4e0131bc59309`, working tree clean except the
pre-existing untracked `.tmp/` directory. No source code was modified before
this audit was written.

Cross-reference: `docs/ipc-reference-implementations.md` (Mozc, MSIME-Windows,
Fcitx 5, and IBus source evidence complete).

---

## 1. Confirmed defects

### A. Duplicate `protocol.version` fields are accepted and later lines override earlier ones — CONFIRMED

Current behavior:

- The server emits one version line at
  `RimeWithWeasel/RimeWithWeasel.cpp:923-930`, so this is an integrity/
  robustness defect, not a normal-path server behavior.
- `WeaselIPC/ResponseParser.cpp:54-56` calls `_ParseProtocolVersionValue()` for
  every matching header line.
- `_ParseProtocolVersionValue()` at `ResponseParser.cpp:128-155` unconditionally
  overwrites `protocol_version_state` and `server_protocol_version`.
- `Feed()` repeats the same overwrite at `ResponseParser.cpp:263-295`.

Concrete violations of the required behavior:

| Input | Current result | Required result |
|---|---|---|
| `version=999` then `version=1` | later valid value overwrites earlier unsupported value; payload is parsed | reject as malformed; no payload |
| `version=1` then `version=999` | rejected because the final line is unsupported | reject; classification should not be "valid" |
| two identical version fields | accepted | reject as malformed |
| duplicate with malformed value, e.g. `version=x` then `version=1` | accepted | reject; no later override |

Existing tests at `test/TestResponseParser/TestResponseParser.cpp:349-675`
cover single-version cases only. No duplicate-version test exists.

Compatibility constraint: old servers omit the field. `_ProtocolAllowsPayload()`
at `ResponseParser.cpp:158-171` intentionally allows `Missing`; this must be
preserved.

### B. Oversized outbound messages are silently truncated and can even collapse to header-only — CONFIRMED

Current behavior:

- `include/PipeChannel.h:170-188` computes the body from
  `write_stream->tellp() * sizeof(wchar_t)` and clamps `data_sz` to `buff_size`
  with no rejection and no fault report.
- `PipeChannel::Write()` at `include/PipeChannel.h:109-113` only sets
  `has_body` and streams into a fixed buffer; it never checks stream state.
- The fixed `wbufferstream` is created at `include/PipeChannel.h:221-229`. Boost
  `basic_bufferbuf::overflow` returns `eof()` when the static buffer is full;
  the stream then enters a fail state and `tellp()` returns `-1`.
- `_Send()` handles `tellp() == -1` by leaving `body_bytes = 0`, so an oversized
  body can be sent as only the 12-byte `PipeMessage` header.
- `_WritePipe()` at `WeaselIPC/PipeChannel.cpp:84-91` does not verify
  `lwritten == s`.

Framing: message-mode named pipe, response =
`[DWORD result][protocol.version=...][action=...][body...][.\n]`
(`WeaselIPCServer/WeaselServerImpl.cpp:117-125`,
`RimeWithWeasel/RimeWithWeasel.cpp:748-950`). Default channel buffer is 64 KiB
(`include/PipeChannel.h:89-92`). `WEASEL_IPC_BUFFER_SIZE` (4 KiB) in
`include/WeaselIPC.h:12-16` is not the active channel buffer.

History: the clamp was introduced upstream in commit `4eca2ac`
(`perf(WeaselIPC): optimize message transmission with dynamic sizing`) and is
present in `origin/master`; it is not a fork-only regression.

Required behavior: never silently truncate; reject explicitly; report through
an existing justified category or a new one only with a concrete consumer;
send no partial logical message; preserve valid messages.

### C. Stale receive buffer after a header-only response — CONFIRMED

Current behavior:

- `WeaselIPC/PipeChannel.cpp:101-115` clears/rewrites the body buffer only in
  the `ERROR_MORE_DATA` branch.
- A 4-byte-only message makes the first `ReadFile()` succeed with `lread = 4`;
  the body buffer is not refreshed.
- `include/PipeChannel.h:141-167` passes the whole fixed buffer
  (`buff_size / sizeof(wchar_t)` wchar values) to the handler with no actual
  byte count.
- `WeaselIPC/ResponseParser.cpp:24-25` constructs a stream over that entire
  window and parses until `.`, so stale body bytes can be observed.

Actual callers of `GetResponseData` include `WeaselTSF/EditSession.cpp:18`,
`WeaselTSF/WeaselTSF.cpp:182` and `:232`, and
`WeaselTSF/Compartment.cpp:273`.

Additional confirmed framing defects in the same function:

- No check that a successful first read returned `rec_len` bytes.
- A second `ERROR_MORE_DATA` is not handled (message larger than buffer).
- No actual-byte count is stored, so the parser cannot be limited to the
  current message.

Required behavior: parser sees only current-message bytes; partial reads and
`ERROR_MORE_DATA` handled explicitly; successful `ReadFile` is not treated as
proof of complete logical response.

### D. Fault-reporter tests are defined but not executed — CONFIRMED

`test/TestResponseParser/TestResponseParser.cpp:882-957` defines five reporter
tests, but `_tmain` at `:959-1021` never calls them. The claim in
`docs/ipc-hardening-final-report.md:85` that CI runs 5 reporter cases is not
true for this checkout. `pipe_send_failure_is_reported_twice` at `:278-294` is
called and provides partial `PipeError` coverage.

### E. Recovery design is not implementable as written — CONFIRMED

`docs/ipc-recovery-design.md` is explicitly design-only (`:1-7`). Confirmed
problems:

- `:37-40` relies on `#1914` primitives (`_WaitIo`,
  `kClientIoTimeoutMs=500`, `kClientFocusTimeoutMs=25`) that do not exist in
  this checkout.
- `:25-27` says no automatic server relaunch, but
  `WeaselTSF/WeaselTSF.cpp:240-282` already spawns a detached thread to run
  `start_service.bat` after six failed echoes.
- `:49-50` treats one version mismatch as a persistent `Degraded` transition;
  the parser is per-response and a single observation is not sufficient.
- The transport already retries `_Send` once after reconnect
  (`include/PipeChannel.h:187-209`), which can duplicate non-idempotent
  commands if the first write reached the server. A recovery module must not
  sit beside this behavior unchanged.
- The doc has no treatment of duplicate version fields or oversized messages.

No recovery state machine is implemented, and none is implemented by this task.

---

## 2. Issues intentionally left unresolved

These are different in kind from A/B/C and are not implemented:

- Server identity and pipe ACL hardening (`PIPE_REJECT_REMOTE_CLIENTS`,
  narrower DACL, server PID/path validation). Evidence:
  `WeaselIPCServer/SecurityAttribute.cpp:9-57`, `:61-72`;
  `WeaselIPC/PipeChannel.cpp:117-125`; Mozc
  `src/ipc/win32_ipc.cc:689-708`. This is a security improvement requiring
  compatibility testing with AppContainer/TSF hosts.
- One-shot connection redesign (Mozc model). Optional architectural redesign;
  changes per-keystroke latency and session lifecycle.
- Generic recovery state machine / circuit breaker. Not justified without
  bounded read primitives and request idempotency/deduplication.
- Replacing `FlushFileBuffers()` or adding overlapped timeouts. Requires
  runtime latency evidence and a Windows VM.
- Broad fault-reporter refactor. Counters have no production consumer; adding
  categories without a consumer violates the task rule.
- Installer comments about unbounded `WaitNamedPipe` are stale relative to
  `WeaselIPC/PipeChannel.cpp:45-57`, but this is documentation drift, not an
  IPC correctness defect.

---

## 3. Proposed changes (to be implemented only after this audit)

| # | Change | Classification | Evidence | Risk |
|---|---|---|---|---|
| A1 | Track whether a version field has been seen; reject any second occurrence (including in `Feed`) before payload dispatch | Required correctness fix | `ResponseParser.cpp:54-56`, `:128-155`, `:263-295` | Low; old servers omit field and remain allowed |
| B1 | Check stream state / projected size before send; report and reject instead of clamp | Required correctness fix | `include/PipeChannel.h:170-188`, `:221-229`; Boost fixed-buffer `overflow` | Medium; need choose existing category or add one with consumer |
| B2 | Verify exact write length in `_WritePipe` | Required correctness fix / reliability | `WeaselIPC/PipeChannel.cpp:84-91`; Mozc `src/ipc/win32_ipc.cc:307-347` | Low |
| C1 | Store actual response byte count from `_Receive`; parse only current-message bytes | Required correctness fix | `PipeChannel.cpp:101-115`; `PipeChannel.h:141-167` | Medium; affects parser length contract |
| C2 | Clear body buffer for every receive and handle success with short read / repeated `ERROR_MORE_DATA` explicitly | Required correctness fix | same | Low |
| T1 | Add regression tests for A/B/C before/alongside fixes | Test | task requirements | Low |
| T2 | Register the five existing reporter tests in `_tmain` | Test execution fix | `TestResponseParser.cpp:882-957`, `:959-1021` | Low; std::thread already included |

No optional redesigns from section 2 are included.

---

## 4. Comparison table

Reference evidence is in `docs/ipc-reference-implementations.md`; line-level
citations are given there for every cell below.

| Concern | Current Weasel | Mozc | MSIME-Windows | Fcitx/IBus | Recommendation |
|---|---|---|---|---|---|
| Connection lifecycle | persistent per-client channel with inline reconnect | one-shot per call | TSF DLL + server, multiple role-specific long-lived pipes; one-shot per request on main pipe | daemon-owned input contexts; IBus reconnect via socket/portal watch, not old context reuse | Keep current architecture; fix framing |
| Request serialization | server `g_api_mutex` + per-connection thread; no client mutex | per-user named mutex + 1 connection | fixed-size frames, `request_id`, bounded pending cache | fcitx batch reply per key; IBus boolean reply + async signals; no event seq | No change for A/B/C; exact write check from B |
| Message framing | message-mode pipe; 4-byte result then text; no byte count to parser | message-mode pipe; `ERROR_MORE_DATA` accumulation | fixed-size `WriteFile` frames, struct size/offset asserts, terminator checks | D-Bus typed marshaling; no Weasel-applicable wire format | Adopt actual-byte-count framing (C) |
| Buffer sizing | 64 KiB fixed; silent clamp/overflow loss (B) | 256 KiB initial, grows on `ERROR_MORE_DATA` | explicit quotas per channel; reject oversized outbound frames | no comparable fixed pipe quota on chosen path | Reject oversize explicitly (B) |
| Timeout behavior | 2 s connect deadline; read path not bounded here | API-level timeout, cancellation unsafe | hello timeout 2 s, commit reply 1500 ms, nonblocking poll | fcitx `fcitx5-remote` fails fast; IBus no per-event ack | Document as limitation; no new waits |
| Cancellation | none on read | `CancelIo` + infinite wait (unsafe) | `CancelIoEx` on client worker; timeout tears down and resets | no generic cancellation in chosen paths | Not applicable to minimal fix |
| Concurrent requests | server mutex serializes | client mutex + single server thread | request IDs correlate 64 pending replies | FIFO EventDispatcher; async signal interleaving in IBus | No change |
| Server identity | user-name pipe, no PID/path check | SID key + optional PID/path check | hello PID binding, SQOS identification, first-instance creation | D-Bus sender name checked for DestroyIC; no crypto | Security improvement, not in scope |
| Pipe security | broad SDDL, no `PIPE_REJECT_REMOTE_CLIENTS` | DACL + `PIPE_REJECT_REMOTE_CLIENTS` | owner-SID/System/AppContainer DACL, fails closed on unknown SID; no `Everyone` | D-Bus bus policy, not portable verbatim | Security improvement, not in scope |
| Protocol versioning | response line, duplicate not rejected (A) | metadata integer checked before send | versioned hello with legacy fallback and capability negotiation | typed D-Bus methods/signals; no duplicate scalar field concept | Reject duplicates; keep Missing compatibility |
| Error propagation | fault reporter + HRESULT barrier | status codes like `SERVER_BROKEN_MESSAGE` | `DeliveryAmbiguous`, epoch invalidation, fail-closed malformed frames | daemon loss visible as missing owner/disconnected; no retry in fcitx5-remote | Keep current; register tests |
| Logging/rate limiting | 5 then 1/10 s per category; no production consumer | no comparable generic reporter found | bounded versioned diagnostic pipe batches | no comparable generic reporter in chosen paths | No new categories |
| Server restart/reconnection | inline retry + TSF relaunch thread | session playback above IPC | tokenized reset, no blind replay of ambiguous requests | IBus reconnect creates new contexts; old state not recreated | Do not implement recovery yet |
| TSF boundary | `DoEditSession` catches and returns S_OK/E_FAIL | n/a | separate reply/worker pipes, focus/epoch fences | typed events; COM objects should not cross server threads | No change |
| Per-keystroke latency | persistent channel avoids per-call connect; synchronous flush present | connect/disconnect per call | dedicated reply pipe + nonblocking commit polling | fcitx batch reply; IBus async engine reply | No latency claim without VM measurement |

---

## 5. Risk analysis and compatibility

- Fix A changes only responses with duplicate version fields. Current server
  never emits them. Missing version remains compatible.
- Fix B changes only responses whose serialized body cannot fit the channel
  buffer; currently those are already corrupted (truncated or header-only).
  Valid responses are unaffected.
- Fix C changes only the length window passed to the parser. A correct
  current-message body must remain parseable. Header-only responses will no
  longer expose stale bytes.
- No source changes have been made as of this audit document.
