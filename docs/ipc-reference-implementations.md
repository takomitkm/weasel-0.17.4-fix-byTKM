# Reference implementations for Weasel IPC hardening

Date: 2026-12-07.

Scope: source-level comparative research for the Weasel audit at fork branch
`fix/ipc-evidence-hardening`, baseline HEAD
`daec576eca24fdd6553f155384a4e0131bc59309`.

Status: complete. Mozc, MSIME-Windows, Fcitx 5, and IBus are covered below with
source-level evidence. Documentation summaries are not used as proof where
source is available.

---

## 1. Mozc (google/mozc) — primary reference

Baseline: `master` HEAD `26a0f5ee9fafebf8524598194390d5510a51000c` (2026-12-01).
The design document requested as `doc/design_doc/mozc_ipc.md` is
`docs/design_doc/mozc_ipc.md` at this HEAD (renamed by commit `1c8121087eb4`).

### 1.1 Connection lifecycle: one-shot calls

Evidence:

- `docs/design_doc/mozc_ipc.md:16-34`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/docs/design_doc/mozc_ipc.md#L16-L34
  IPC is performed for every key event. The design says an `IPCClient` is
  created, `Call()` is made, and the client is destroyed per event; it also
  explicitly warns that slow steps damage performance.
- `src/ipc/ipc.h:108-150`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/ipc.h#L108-L150
  `IPCClient` is synchronous/single-use on Windows and Linux; after `Call()`
  the handle is closed and it cannot be reused.
- `src/ipc/win32_ipc.cc:746-775`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/win32_ipc.cc#L746-L775
  `IPCClient::Call()` sends the request, receives the response, sets
  `connected_ = false`, and resets the pipe handle.
- `src/client/client_impl.cc:654-656`, `330-341`, `384-394`, `633-721`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/client/client_impl.cc#L330-L341
  Each command constructs a fresh client through the factory; key events call
  `EnsureCallCommand()` and then `Call()`.
- Test: `src/ipc/ipc_test.cc:108-161`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/ipc_test.cc#L108-L161
  Creates a fresh `IPCClient` per request in loops of 100.

Guarantees: one transaction = one client + one pipe connection + one request +
one response + close. No persistent client transport state. Logical sessions
remain above IPC (`commands::Input.id` / `Output.id`;
`src/protocol/commands.proto:1061-1160`, `1370-1406`;
`src/session/session_handler.cc:322-415`).

Does **not** guarantee: low/zero latency, multiplexing, streaming, or stateless
server logic. The design document itself calls out the per-event cost.

Applicability to Weasel: the isolation principle is useful, but Weasel already
has a per-session client channel. Converting to one-shot connections is an
optional architectural redesign, not justified by defects A/B/C.

### 1.2 Request serialization

Evidence:

- `src/ipc/win32_ipc.cc:90-147`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/win32_ipc.cc#L90-L147
  `IPCClientMutexBase` creates a named kernel mutex per user SID and channel.
- `src/ipc/win32_ipc.cc:149-187`:
  Separate mutexes for `session`, `renderer`, and fallback channels.
- `src/ipc/win32_ipc.cc:635-665`:
  `IPCClient::Init()` acquires the mutex with a 10-second timeout before
  opening the pipe.
- `src/session/session_server.cc:52-56`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/session/session_server.cc#L52-L56
  Windows uses `kNumConnections = 1` to limit DoS risk.
- `src/ipc/win32_ipc.cc:520-612`:
  `IPCServer::Loop()` handles one connection/request/response/ACK cycle at a
  time.
- Tests: `src/ipc/ipc_test.cc:56-58`, `119-145` (Windows test uses one thread;
  POSIX uses five); `src/ipc/ipc_path_manager_test.cc:97-114` tests path-manager
  thread safety, not pipe concurrency.

Guarantees: cooperating Mozc clients serialize connection setup; the session
server is single-threaded on Windows; different channels use different mutexes.

Does **not** guarantee: non-cooperating clients honor the mutex; fairness;
abort on mutex timeout (the code logs and continues; `WAIT_ABANDONED` is also
accepted at `src/ipc/win32_ipc.cc:649-664`).

Applicability: relevant if a Weasel server remains single-pipe/single-thread,
but a mutex is not a substitute for endpoint ACLs or request-size limits.

### 1.3 Partial reads/writes and framing

Evidence:

- `src/ipc/ipc.h:58`: initial read buffer `16 * 16384` = 256 KiB.
- `src/ipc/win32_ipc.cc:473-480`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/win32_ipc.cc#L473-L480
  Server pipe uses `PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
  PIPE_REJECT_REMOTE_CLIENTS`.
- `src/ipc/win32_ipc.cc:699-702`: client sets `PIPE_READMODE_MESSAGE` to get
  `ERROR_MORE_DATA` semantics.
- `src/ipc/win32_ipc.cc:307-347`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/win32_ipc.cc#L307-L347
  `SendIpcMessage()` checks `num_bytes_written != msg.size()` and returns
  `IPC_UNKNOWN_ERROR` ("Data truncated").
- `src/ipc/win32_ipc.cc:349-418`:
  https://github.com/google/mozc/blob/26a0f5ee9fafebf8524598194390d5510a51000c/src/ipc/win32_ipc.cc#L349-L418
  `RecvIpcMessage()` grows the buffer on `ERROR_MORE_DATA`, accumulates total
  bytes, and resizes to the actual total.
- Test: `src/ipc/ipc_test.cc:75-103`, `127-139` echo tests from 16 bytes to
  1 MiB including ±1/±31/±63 boundary variations.

Guarantees: message boundaries come from Windows message-mode pipes; reads
continue across `ERROR_MORE_DATA`; short writes are rejected.

Does **not** guarantee: no retry on partial write, no wire length header, and
no response-size cap in `RecvIpcMessage()` (buffer doubling is unbounded there).
Empty responses are warned about and then forcibly disconnect the client
(`src/ipc/win32_ipc.cc:575-581`).

Applicability: directly supports Weasel fixes B and C: reject short writes,
accumulate only the bytes of the current message, and do not hand the parser a
fixed stale window.

### 1.4 Truncated messages and payload validation

Evidence:

- Short-write check: `src/ipc/win32_ipc.cc:339-345`.
- `ERROR_MORE_DATA` accumulation: `src/ipc/win32_ipc.cc:349-418`.
- Invalid protobuf request: `src/session/session_server.cc:90-95` clears the
  response and continues.
- Client response parse failure: `src/client/client_impl.cc:705-710` maps to
  `SERVER_BROKEN_MESSAGE`.
- Server ensures non-empty output: `src/session/session_handler.cc:400-405`.

Guarantees: transport short writes and application-level parse failures are
detected; empty outputs are treated as server disconnect conditions.

Does **not** guarantee: checksum/MAC/signature; detection of a truncated byte
stream that still parses as protobuf. No dedicated corruption test was found in
`ipc_test.cc`.

Applicability: Weasel should keep separate framing and payload-validation
checks; protocol-validity failure must be request-scoped.

### 1.5 Timeouts and cancellation

Evidence:

- `src/ipc/ipc.h:141-150`: `Call()` returns false on timeout; negative timeout
  means wait forever.
- `src/ipc/win32_ipc.cc:203-271`: `SafeCancelIO()` calls `CancelIo()` then
  `WaitForSingleObject(..., INFINITE)`; comments explicitly say this is unsafe
  and may block forever.
- `src/ipc/win32_ipc.cc:275-305`: `SafeWaitOverlappedResult()` maps timeout to
  `IPC_TIMEOUT_ERROR`.
- `src/client/client_impl.cc:82-95`: default 30 s release / 100 s debug;
  destructor `DeleteSession` uses 1 s.
- `src/session/session_server.cc:57`: server timeout 5 s;
  `src/ipc/ipc.h:225-231` has `TODO(taku): timeout is not implemented properly`.
- `src/client/server_launcher.cc:70-77`, `103-211`: startup waits up to 20 s,
  then pings 20 × 1 s.

Guarantees: normal overlapped read/write waits return `IPC_TIMEOUT_ERROR` on
expiry; pipe-open wait is bounded; mutex acquisition is attempted with a
timeout.

Does **not** guarantee: hard deadlines; the cancellation path can wait
indefinitely; request processing time is not bounded by the IPC timeout;
negative/infinite timeout is supported.

Applicability: Mozc is not a precedent for hard real-time keyboard latency.
Weasel must not claim Windows timing verification without runtime evidence.

### 1.6 Preventing a client from blocking the server indefinitely

Evidence:

- `src/ipc/win32_ipc.cc:590-611`: the server avoids `FlushFileHandles()` on a
  non-reading client; it waits at most 100 ms for ACK/disconnect, then calls
  `DisconnectNamedPipe()`.
- `src/ipc/win32_ipc.cc:769-774`: client disconnects after reading.
- `src/ipc/win32_ipc.cc:386-391`: `ERROR_BROKEN_PIPE` is treated as ACK success.
- `src/ipc/win32_ipc.cc:568-570`, `src/session/session_server.cc:57`: request
  read uses configured server timeout.
- `src/ipc/win32_ipc.cc:551-560`: five successive connection failures make the
  server loop give up.

Guarantees: after sending, the server waits only 100 ms before disconnect;
one slow transaction bounds the single-threaded server by its configured
wait(s), subject to the unsafe cancellation caveat.

Does **not** guarantee: a client that never sends is bounded by more than the
request timeout; no per-client rate limiting; no malicious-client test found.

Applicability: the ACK/disconnect pattern is a useful reference. Weasel's
current `FlushFileBuffers()` in `_WritePipe`
(`WeaselIPC/PipeChannel.cpp:84-91`) is a synchronous flush on the client side
and should be reviewed separately before any latency claim.

### 1.7 Server identity and endpoint protection

Evidence:

- `docs/design_doc/mozc_ipc.md:16-20`: user-private endpoint naming.
- `src/base/const.h:91`, `124`: pipe prefixes.
- `src/ipc/ipc_path_manager.cc:91-140`: Windows key is SHA-1 of user SID,
  hex-escaped (deterministic, not random).
- `src/ipc/ipc_path_manager.cc:304-422`: `IsValidServer(pid, server_path)`
  compares the pipe server PID's image NT path with the expected server path.
- `src/ipc/win32_ipc.cc:689-708`: client opens with `SECURITY_SQOS_PRESENT |
  SECURITY_IDENTIFICATION | SECURITY_EFFECTIVE_ONLY`, then validates server PID.
- `src/base/win32/win_sandbox.cc:197-220`: `kSharablePipe` DACL grants GA to
  LocalSystem, Administrators, ALL APPLICATION PACKAGES, and current user, with
  a low mandatory label.
- `src/base/win32/win_sandbox_test.cc:160-194`: exact SDDL assertions.
- `src/ipc/win32_ipc.cc:473-480`: `PIPE_REJECT_REMOTE_CLIENTS`.

Guarantees: local-only pipe at the Win32 API level; per-user-SID endpoint name;
DACL restricts access; optional server image-path validation if the caller
supplies `server_path`; invalid PID (`-1`) is rejected.

Does **not** guarantee: "current user only" (SYSTEM, Administrators, and
ALL APPLICATION PACKAGES also have access); code-signature authentication;
per-message MAC; server-side peer PID validation on Windows; secrecy against
same-user processes. Legacy interfaces with empty `server_path` disable path
validation.

Applicability: Weasel's pipe name includes the user name
(`include/WeaselIPC.h:187-194`) and its server DACL grants `EVERYONE` full file
access plus ALL APP PACKAGES
(`WeaselIPCServer/SecurityAttribute.cpp:9-57`, `61-72`), and it does not use
`PIPE_REJECT_REMOTE_CLIENTS` (`WeaselIPC/PipeChannel.cpp:117-125`). These are
security improvements to consider, but they are not needed to fix A/B/C and are
not implemented in this task.

### 1.8 Startup, shutdown, reconnection

Evidence:

- `src/ipc/win32_ipc.cc:437-500`: server creates/loads path, creates named pipe
  with `FILE_FLAG_FIRST_PIPE_INSTANCE`, saves path, signals connected.
- `src/ipc/win32_ipc.cc:500-518`: termination sets quit event and joins thread.
- `src/server/mozc_server.cc:95-130`: `ProcessMutex("server")` ensures one
  server process.
- `src/session/session_server.cc:65-77`: startup signals a named event and
  starts a watchdog.
- `src/client/server_launcher.cc:103-211`: launcher pings, spawns server, waits
  on event/process, retries pings.
- `src/client/client_impl.cc:152-232`, `384-438`, `551-558`, `818-822`:
  `EnsureConnection()` / `EnsureSession()`; on `SERVER_SHUTDOWN` /
  `SERVER_INVALID_SESSION`, recreates session and replays history, then retries.
- `src/ipc/named_event.cc:84-104`, `107-137`, `169-248`: event owner/listener.
- Tests: `src/ipc/named_event_test.cc:90-160`;
  `src/client/client_impl_test.cc:919-1257` session playback.

Guarantees: one server process; readiness can be awaited; each call creates a
new client; session/history recovery lives above IPC; fatal client state is
sticky until reset.

Does **not** guarantee: zero lost keystrokes during restart; in-flight command
completion; graceful shutdown success.

Applicability: supports the recommendation that recovery belongs in the client
session / higher-level IME logic, not in the parser or a generic transport
framework.

### 1.9 Protocol versioning

Evidence:

- `src/ipc/ipc.h:60-61`: `IPC_PROTOCOL_VERSION = 3`.
- `src/ipc/ipc.proto:30-50`: `IPCPathInfo` carries `protocol_version`,
  `product_version`, `key`, PID, TID.
- `src/ipc/ipc_path_manager.cc:189-222`: server writes version/product/PID.
- `src/client/client_impl.cc:658-692`: client sets its version, reads server
  version, rejects mismatch before sending the command.
- `src/client/client_impl.cc:743-816`: newer server → fatal mismatch; older →
  force terminate/restart once; shutdown if compatible.
- Tests: `src/client/client_impl_test.cc:674-844` version mismatch/update cases.

Guarantees: exact protocol integer equality is required; version is in endpoint
metadata, available before the command; tests cover several update scenarios.

Does **not** guarantee: semantic negotiation inside one integer, correct
version bumps, compatibility for clients that bypass the check, or protobuf
forward/backward compatibility beyond schema rules.

Applicability: Weasel's version line is parsed from the response after the
request has already been sent. Moving it to a pre-call probe would be an
architectural change; rejecting duplicate/invalid values in the response is a
minimal, justified hardening.

### 1.10 Per-keystroke IPC trade-offs

Evidence: `docs/design_doc/mozc_ipc.md:16-34`;
`src/client/client_impl.cc:654-656`, `330-341`;
`src/ipc/win32_ipc.cc:769-774`, `386-391`, `590-611`, `426-433`;
`src/session/session_server.cc:52-56`.

Guarantees: simple one-shot isolation; a normal successful call disconnects
immediately rather than waiting the full 100 ms ACK timeout.

Does **not** guarantee: a measured latency number/SLA; p95/p99; absence of
mutex wait, `CreateFile`, or server-processing cost. The benchmark found
(`src/session/session_handler_benchmark_test.cc:108-140`) measures in-process
session handling, not IPC.

Applicability: Mozc deliberately accepts extra setup/teardown for isolation.
Weasel should not imitate this without latency measurement; the immediate goal
is bounded, correct handling of the existing channel.

---

## 2. MSIME-Windows (metasequoiaime/MSIME-Windows) — primary Windows reference

Baseline: default branch `develop`, pushed 2026-12-06; source URLs below use
`raw.githubusercontent.com/metasequoiaime/MSIME-Windows/HEAD/...` unless a
specific revision is needed. This is a different product from Weasel: MSIME is
a TSF DLL plus a from-scratch out-of-process server. The split itself is an
architectural choice; frame sizes, opcodes, timeouts, SDDL, and validation
predicates below are implementation specifics.

### 2.1 TSF and out-of-process server separation

Evidence:

- `windows/src/DllMain.cpp:21-54`, `windows/README.md`, `server/README.md`,
  `server/src/main.cpp:95-291`: the TSF DLL lives in each host; the server owns
  the engine, watchdog, candidate window, and background services.
- `windows/src/IPC/Ipc.cpp:862-882`: `InitIpc()` sets
  `canUseSharedMemory = false` and opens named pipes; shared memory remains for
  legacy/UILess snapshots only (`TryReadCandidatePageFromSharedMemory` at
  `:916-924`; server writes at `server/src/ipc/ipc.cpp:343-421`, `1470-1493`).
- `server/src/main.cpp:39-67`: watchdog sees server crash as pipe breakage.

Guarantees: host processes do not execute engine code; a server crash is
externally visible. Does **not** guarantee: in-process fallback for candidate
computation.

Applicability: analogous to Weasel's TSF DLL + `WeaselServer.exe`; MSIME's
stronger handshake/fencing is the valuable pattern, not its wire format.

### 2.2 IPC channels

`engine/contracts/windows_ipc.h:18-42` defines seven named-pipe channels:

| Channel | Direction | Responsibility |
|---|---|---|
| Main `\\.\pipe\FanyImeNamedPipe` | TSF → server | keys, lifecycle, UI, status, negotiation, correlated request IDs |
| Reply `\\.\pipe\FanyImeToTsfNamedPipe` | server → TSF | per-request replies and handshake ACKs |
| Worker `\\.\pipe\FanyImeToTsfWorkerThreadNamedPipe` | server → TSF worker | async config, focus fences, commit pushes, voice |
| Aux `\\.\pipe\FanyImeAuxNamedPipe` | settings/UI → server | session-less text commands |
| Diagnostic `\\.\pipe\FanyImeTsfDiagnosticNamedPipe` | TSF → server | bounded versioned log batches |
| Voice control `\\.\pipe\FanyImeVoiceControlNamedPipe` | Tauri/UI → server | voice lifecycle |
| Stats `\\.\pipe\FanyImeStatsNamedPipe-<sessionid>` | TSF → server | optional committed-text class counts |

Role-tagged hello frames are at `windows_ipc.h:217-239`; server creates
endpoints at `server/src/ipc/ipc.cpp:423-471`, `476-597`; listener threads at
`server/src/ipc/event_listener_pipes.cpp:340-405`, `687-825`, `827-976`,
`978-1129`, `1131-1218`; client ID is bound to PID at
`event_listener_pipes.cpp:271-294`.

Guarantees: separate synchronous and async paths; role-tagged connections;
source-PID checks for stats/diagnostics. Does **not** guarantee: cryptographic
authentication.

Applicability: Weasel currently uses one bidirectional logical channel. Splitting
channels is an optional architectural redesign, not part of A/B/C.

### 2.3 Framing and request/response correlation

Evidence:

- `engine/contracts/windows_ipc.h:83-94`: `FanyImeNamedpipeData`, 304 bytes,
  `alignas(8)`; `:247-252`: reply struct 416 bytes; `:265-269`: worker struct
  404 bytes; `:316-343`: static asserts on sizes/offsets; `:12-16`: UTF-16 is
  fixed at 2 bytes.
- Message-type pipes; one `WriteFile` of a fixed-size struct is one frame. The
  server treats any short/zero write as failure
  (`server/src/ipc/pipe_write_policy.h:7-13`, `server/src/ipc/ipc.cpp:81-104`);
  the client requires `bytesWritten == sizeof(packet)`
  (`windows/src/IPC/Ipc.cpp:1512-1533`).
- Request IDs: `windows_ipc.h:87`, `:41-42`; client allocation at
  `windows/src/IPC/Ipc.cpp:1927-1933`; server echo at
  `server/src/ipc/event_listener.cpp:1056-1091`; client bounded pending cache
  at `windows/src/IPC/Ipc.cpp:308-358`, `:1663-1810`, `MaxPendingReplyCount=64`
  at `:64`.
- Versioned hello/capability negotiation: `engine/contracts/ipc_negotiation.h:57-101`,
  `:120-128`; legacy unversioned hello accepted at `:76-79`.
- Test: `engine/contracts/tests/windows_ipc_contract.cpp:29+` checks byte-level
  offsets, opcode values, stale ACK rejection, malformed voice payloads, and
  terminator rules.

Guarantees: fixed ABI across x86/x64; a late reply cannot be consumed as the
next key's reply; version negotiation before full operation. Does **not**
guarantee: checksums, sequence numbers, replay protection on the wire, or
generic TLV validation.

Applicability: exact write-length checking and request-ID correlation are
proven ideas. Weasel B fix will adopt exact write checking; request IDs would
be an architectural redesign and are out of scope.

### 2.4 Async notifications and ordering fences

Evidence:

- Reply opcodes: `windows_ipc.h:345-388`; worker opcodes: `:390-550`.
- Commit reply timeout: `FANY_IME_COMMIT_REPLY_TIMEOUT_MS=1500`, nonblocking
  `TryReadCommitReplySlice`, `DeliveryAmbiguous` when a request was written but
  the reply was lost (`windows/src/IPC/Ipc.h:150-226`).
- Worker dispatch: `windows/src/IME/MetasequoiaIME_IpcWorker.cpp:270+`, posting
  to the TSF window with focus/epoch checks at `:129-176`.
- Handshake ordering: `windows/src/IPC/Ipc.cpp:931-955`, `2071-2194`;
  `server/src/ipc/event_listener_pipes.cpp:146-160`, `486-499`. Keys are not
  sent until both reverse endpoints are registered and a focus token is echoed.
- Failed writes invalidate the active epoch
  (`server/src/ipc/ipc.cpp:1578-1652`, `1654-1725`).

Guarantees: async work cannot overtake key responses; stale async commits are
fenced. Does **not** guarantee: reliable delivery of fire-and-forget worker
notifications; unknown future opcodes are ignored
(`MetasequoiaIME_IpcWorker.cpp:351-366`).

Applicability: confirms that recovery belongs at client-session/lifecycle
level, with explicit deduplication/fencing, not blindly in transport.

### 2.5 Buffer limits

Evidence (`server/src/ipc/ipc.cpp`):

- Main inbound quota `sizeof(FanyImeNamedpipeData) * 128` at `:423-431`
  (comment: 4 KiB held only 13 frames).
- Reply `sizeof(FanyImeNamedpipeDataToTsf) * 64` = 26,624 bytes at `:457-463`;
  worker `sizeof(...) * 32` = 12,928 bytes at `:465-471`.
- Candidate string 200 UTF-16 units / max length 199
  (`engine/contracts/ipc_protocol_limits.h:7-8`; asserts at `windows_ipc.h:316-326`).
- Diagnostic 1024 units/record, 256 records/32K units queue (`:1382-1400`);
  stats frame 16 KiB (`windows_ipc.h:31`).
- Pending-reply cache 64 entries (`windows/src/IPC/Ipc.cpp:64`, `:327-339`).

Guarantees: fixed-size arrays with explicit terminator validation. Does **not**
guarantee: dynamic resizing; oversized server payloads are rejected
(`server/src/ipc/ipc.cpp:1584-1589`, `:1735-1740`); oversized client pinyin is
truncated to 127 units without error (`:1223-1232`).

Applicability: supports B's "reject oversize explicitly" requirement; do not
copy MSIME's numeric limits.

### 2.6 Malformed messages and failure handling

Evidence:

- `IsValidMainPipeFrame` at `server/src/ipc/event_listener_pipes.cpp:220-259`
  checks known event type, pinyin length, terminators, per-type shapes; invalid
  frames cause disconnect at `:436-441`.
- `ReadPipeHello` at `:283-294` requires exact size, nonzero client ID,
  matching pipe role, and PID match; `kPipeHelloTimeout=2s` at `:29`.
- Client `IsValidServerReply` rejects out-of-range opcodes and missing
  terminator (`windows/src/IPC/Ipc.cpp:308-323`); invalid frames clear caches
  and close the pipe (`:1759-1767`).
- Worker unknown opcodes are skipped (`MetasequoiaIME_IpcWorker.cpp:351-366`);
  text opcodes require terminators.
- Failed server writes invalidate epoch and enqueue session invalidation
  (`server/src/ipc/ipc.cpp:1578-1725`); client failed writes mark
  `DeliveryAmbiguous` and never replay (`windows/src/IPC/Ipc.cpp:1518-1534`);
  reply timeout tears down and reconnects with tokenized reset
  (`:1636-1648`, `:1731-1809`).
- Tests: `tests/pipe-probe/main.cpp:76-159` (real server, new/legacy client,
  protocol mismatch, reconnect after rejection);
  `server/tests/src/test_ipc_protocol_constants.cpp:10+`,
  `test_pipe_write_policy.cpp:4-11`, `test_active_client_state.cpp:5-157`,
  `windows/tests/reconnect_recovery.cpp`, `commit_reply_not_ready.cpp`,
  `client_fallback.cpp:3-16`.

Guarantees: bounded reads and fail-closed behavior on malformed frames; no
blind replay of ambiguous commands. Does **not** guarantee: generic TLV
validation or corruption tests for every opcode.

Applicability: strongly supports the task's "do not blindly retry key events"
rule. Weasel's `_Send` inline retry (`include/PipeChannel.h:187-209`) is the
opposite pattern and must be considered before any recovery work.

### 2.7 Thread lifetime and shutdown

Evidence:

- `server/src/main.cpp:174-188` starts a worker thread and six listener
  threads; `:275-286` joins them in order; `:288` closes IPC.
- Listener wake/shutdown helpers `WakeNamedPipeListenersForShutdown`
  (`event_listener_pipes.cpp:319-332`) and `ShutdownPipeClients`
  (`server/src/ipc/ipc.cpp:1406-1468`) disconnect handles and wait up to 3 s for
  active handlers; detached handler threads are tracked by
  `BeginPipeClientHandler`/`EndPipeClientHandler` (`ipc.cpp:700-749`).
- Client worker thread uses `_shouldStopIpcThread` + `_ipcStopEvent` +
  `CancelIoEx` and is joined before closing handles
  (`windows/src/IME/MetasequoiaIME.cpp:354-383`, `:863-874`, `:978-1004`;
  reader at `MetasequoiaIME_IpcWorker.cpp:296+`).

Guarantees: bounded shutdown for listeners; explicit join ordering. Does **not**
guarantee: completion if a handler ignores `DisconnectNamedPipe` (shutdown
proceeds after 3 s with a log). **Unverified:** no call site for
`WakeNamedPipeListenersForShutdown`/`ShutdownPipeClients` was found in the
inspected files; do not claim graceful drain always runs.

Applicability: if recovery is ever implemented, worker lifetime must be joined
on `Disconnect()`, not from TSF callbacks.

### 2.8 Security descriptors and access restrictions

Evidence:

- `BuildPipeSecurityDescriptorSddl` at `server/src/ipc/ipc.h:16-38`: SDDL
  `S:(ML;;NW;;;LW)D:(A;;FA;;;SY)(A;;FA;;;<owner_sid>)(A;;0x12019b;;;AC)`.
  LocalSystem and the server owner SID get full access; app containers get
  generic read/write minus `FILE_CREATE_PIPE_INSTANCE`; a low mandatory label
  permits low-integrity/AppContainer hosts. If the owner SID is unknown, pipe
  creation fails closed (`server/src/ipc/ipc.cpp:261-266`).
- `FILE_FLAG_FIRST_PIPE_INSTANCE` defeats name squatting
  (`server/src/ipc/ipc.cpp:252-302`).
- Client `CreateFile` uses `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION`
  (`windows/src/IPC/Ipc.cpp:575-590`, `:1817-1841`).
- Hello `client_id` high 32 bits must equal the pipe client PID
  (`event_listener_pipes.cpp:271-294`); stats/diagnostics also compare source
  PID (`:1175-1182`, `stats_pipe.cpp:78-88`).
- Tests: contract tests at `engine/contracts/tests/windows_ipc_contract.cpp:29+`;
  no DACL/squatting test found.

Guarantees: no `Everyone` DACL; app containers cannot create pipe instances;
PID binding. Does **not** guarantee: cryptographic authentication or exclusion
of all same-SID processes.

Applicability: a security improvement candidate for Weasel, not needed for
A/B/C. Weasel's current DACL grants `EVERYONE` full access
(`WeaselIPCServer/SecurityAttribute.cpp:35-45`, `:61-72`).

### 2.9 Boundary-condition test inventory

Covered: real-server pipe probe with handshake, mismatch, reconnect
(`tests/pipe-probe/main.cpp:76-159`); ABI contract assertions; write policy
(`test_pipe_write_policy.cpp`); active-client/epoch invalidation; ambiguous
commit (`windows/tests/client_fallback.cpp:3-16`); commit reply not ready;
focus/key recovery.

Not covered / unverified: real truncated/corrupt frame through every reader;
DACL behavior; first-instance squatting; the 3-second shutdown timeout;
generated-fixture details; call sites of shutdown drain helpers.

---

## 3. Fcitx 5 / IBus — supplementary references

Baselines: fcitx/fcitx5 `master` HEAD
`373a3ad4983ac07054d6ce3967a59c356af942ec`; ibus/ibus `main` HEAD
`c8ea86d8120a7c33f53f2f5e90390fedac0db41f`. Only client/daemon lifecycle,
async event delivery, daemon-failure reflection, engine isolation, and
protocol-boundary code was inspected. Fcitx5's representative client protocol
here is the D-Bus portal frontend; XIM, Wayland, and IBus frontends have
separate lifecycle paths and are not covered.

### 3.1 Client session creation and destruction

fcitx5:

- `InputMethod1::createInputContext` takes `a(ss)` and returns `oay`; it captures
  the caller's unique bus name, creates `DBusInputContext1`, registers it at
  `/org/freedesktop/portal/inputcontext/<id>`, and returns path + UUID.
  `src/frontend/dbusfrontend/dbusfrontend.cpp:112-113`, `:129`, `:537-555`:
  https://github.com/fcitx/fcitx5/blob/master/src/frontend/dbusfrontend/dbusfrontend.cpp#L537-L555
- The base `InputContext` constructor registers with `InputContextManager` and
  posts `InputContextCreatedEvent`. `src/lib/fcitx/inputcontext.cpp:95-106`.
- Destruction routes: sender-checked `DestroyIC` (`dbusfrontend.cpp:356-359`,
  vtable `:486`), client bus-name watcher deleting the context when the name
  disappears (`:130-137`), and destructor calling `InputContext::destroy()`
  (`:169`). `InputContext::destroy()` emits `InputContextDestroyedEvent` and
  unregisters (`inputcontext.cpp:110-120`).
- Manager `finalize()` deletes all remaining contexts and refuses later
  registration (`inputcontextmanager.cpp:135-142`, `:154-178`).

Guarantees: another client cannot destroy a session; client disconnect is
detected and the daemon-side context is deleted. Does **not** guarantee: any
client-side reconnect policy for the D-Bus portal in this repository
(separate Qt/GTK IM modules were not inspected).

IBus:

- `ibus_bus_create_input_context()` calls `CreateInputContext`, reads the object
  path, and creates `IBusInputContext` on the same `GDBusConnection`
  (`src/ibusbus.c:932-962`; `src/ibusinputcontext.c:851-881`). Async creation is
  explicitly two steps (`ibusbus.c:980-1020`, `:1023-1055`).
- Daemon handler reads the caller, creates `BusInputContext`, registers it, and
  returns its path (`bus/ibusimpl.c:1206-1280`). The daemon context stores and
  references the client connection (`bus/inputcontext.c:2895-2936`).
- Client connection close destroys `BusConnection`, whose closed handler
  destroys the `BusInputContext` (`bus/connection.c:79-117`,
  `bus/inputcontext.c:403-411`, `:815-860`, `ibusimpl.c:1176-1197`).
- Client close uses generic `Service.Destroy` via `IBusProxy`
  (`src/ibusproxy.c:96-150`, `src/ibusinputcontext.h:75-80`).

Guarantees: daemon contexts are bound to the caller connection and reaped when
it dies. Does **not** guarantee: a dedicated `DestroyInputContext` method;
`Service.Destroy` is fire-and-forget and skipped if the connection is closed.

### 3.2 Async event delivery

fcitx5:

- `Instance::postEvent()` invokes handlers directly in phase order, returns
  false when exiting, filters on `event.filtered()`, and has **no try/catch**
  (`src/lib/fcitx/instance.cpp:1720-1781`).
- `InputContextPrivate::pushEvent()` queues when blocked or calls
  `deliverEvent()` immediately (`src/lib/fcitx/inputcontext_p.h:59-72`).
  `deliverEvent()` offers the event to internal handlers first; unconsumed
  events call client-facing implementations such as `commitStringImpl()`
  (`:89-140`). Blocked commits are coalesced (`:142-152`).
- D-Bus output goes through signals (`commitStringDBusTo`,
  `updateFormattedPreeditTo`, `forwardKeyDBusTo`;
  `dbusfrontend.cpp:180-202`, `:277-291`). `ProcessKeyEventBatch` blocks events,
  runs the key event, then returns all outputs with the handled boolean as
  `a(uv)b` (`:557-577`, vtable `:487-490`).
- `EventDispatcher` is a mutex-protected FIFO attached to an `EventLoop`;
  dispatch swaps the queue under lock (`src/lib/fcitx-utils/eventdispatcher.cpp:20-74`).
  Tests: `test/testeventdispatcher.cpp:35-57`, `:84-104`, `:61-79`, `:107-132`
  (FIFO order, expired-context suppression, recursion, null).

Guarantees: batched per-key output preserves accumulated event order;
scheduled callbacks are FIFO and may come from other threads. Does **not**
guarantee: ordinary internal events are synchronous handler dispatch; no global
sequence/ack; `schedule()` can drop a callback if no event loop is attached.

IBus:

- `ProcessKeyEvent` has sync and async D-Bus variants
  (`src/ibusinputcontext.c:1036-1106`); daemon replies `(b)` only after the
  engine proxy completes (`bus/inputcontext.c:1143-1162`). Engine output arrives
  as D-Bus signals deserialized into GObject signals
  (`ibusinputcontext.c:607-848`).
- `ForwardKeyEvent` adds `IBUS_FORWARD_MASK` to avoid reprocessing
  (`ibusinputcontext.c:793-808`). `NameOwnerChanged` is re-emitted
  (`ibusbus.c:270-292`).

Guarantees: handled boolean is returned after engine processing. Does **not**
guarantee: sequence numbers or per-event ack; signals and async completions can
interleave. `src/tests/ibus-inputcontext.c:86-97` documents that
`get_engine()` may return NULL after synchronous `set_engine()` because the
daemon sets the engine asynchronously.

### 3.3 Daemon failure reflection

fcitx5: `Instance::~Instance()` calls `inputContextManager_.finalize()` before
addon unload (`instance.cpp:1356-1363`); the frontend destructor only releases
the portal bus name (`dbusfrontend.cpp:639-641`)—no explicit shutdown signal.
`fcitx5-remote` reports a missing owner/connection with exit code 1 and has no
retry loop (`src/tools/remote.cpp:156-175`, `:219-252`).

IBus: `_connection_closed_cb()` calls `ibus_bus_close_connection()`, which clears
the connection, emits `disconnected`, and sets `connected = FALSE`
(`ibusbus.c:327-374`); `ibus_bus_is_connected()` checks object/closed/flag
(`:921-930`). All context proxies share the bus connection and are destroyed on
close (`ibusinputcontext.c:851-881`, `ibusproxy.c:133-140`). Reconnect is
triggered by socket file monitor or portal name watch, not the close callback
(`ibusbus.c:563-576`, `:715-729`). `src/tests/ibus-inputcontext-create.c:76-89`
asserts creation fails when the connection is closed.

Guarantees: daemon loss becomes `disconnected` / missing owner and proxy
destruction. Does **not** guarantee: automatic recreation of old contexts after
reconnect; clients must create new contexts and reapply state.

### 3.4 Engine failure isolation

fcitx5 has **no process isolation**: addons are in-process shared libraries
(`src/lib/fcitx/addonmanager.cpp:191-210`,
`sharedlibraryloader.cpp:68-138`). Load-time failure marks the addon failed
(`addonmanager.cpp:176-178`, `:202-205`); factory exceptions are caught
(`sharedlibraryloader.cpp:112-137`). Runtime event handlers are called directly
with no catch (`instance.cpp:1733-1745`). Therefore an engine crash or infinite
loop takes down the daemon and all clients.

IBus runs engines as separate spawned child processes: `bus_component_start()`
uses `g_spawn_async` with `G_SPAWN_DO_NOT_REAP_CHILD` and a child watch
(`bus/component.c:340-391`); `bus_component_child_cb()` restarts only when
`component->restart` is set (`:324-338`, setter `:311-317`). Engine proxies use
the engine process's `BusConnection` (`bus/factoryproxy.c:61-77`,
`bus/engineproxy.c:779-803`, `:915-918`); close destroys the proxy
(`ibusproxy.c:133-140`), the context sets engine to NULL
(`bus/inputcontext.c:2595-2605`), and `ProcessKeyEvent` returns FALSE with no
engine (`:1130-1162`). Global-engine fallback exists
(`bus/ibusimpl.c:1051-1085`, `:1343-1367`).

Guarantees: engine process death does not kill the daemon/client; unhandled
keys pass through. Does **not** guarantee: restart by default (opt-in flag;
default unverified), or end-to-end engine-death test (proxy test only covers
cancellation/timeout, `bus/test-engineproxy.c:239-245`).

### 3.5 Portable ideas for Windows TSF

Design inferences, not source-verified TSF behavior:

1. Explicit daemon-side session with owner identity and disconnect reaper, not
   just a COM refcount—mirrors fcitx's service watcher and IBus's
   `BusConnection` association.
2. Batch output per key and keep the key path bounded; return handled/not-
   handled and apply commit/preedit in one `ITfEditSession`. Mirrors fcitx's
   `ProcessKeyEventBatch` and avoids IBus-style signal interleaving.
3. Stamp async replies with a context generation/focus token; discard late
   replies after focus/document/session change. Mirrors fcitx's
   `scheduleWithContext` validity check and addresses IBus's documented async
   engine-set race.
4. Fail open when daemon/engine unavailable: let the key pass through and
   surface unavailable state; never block the UI thread waiting on a dead
   server. Mirrors `fcitx5-remote` and IBus's no-engine FALSE return.
5. Preserve the server process as the engine isolation boundary; Weasel already
   has this shape. IBus supports separate engine processes; fcitx5 lacks crash
   isolation.
6. Use a small versioned protocol with opaque handles, explicit destroy, typed
   events, request IDs, and strict length validation over Windows named pipes.
   Do **not** copy D-Bus name-owner semantics, Unix socket monitoring,
   `g_spawn`, or SIGTERM literally.
7. Keep COM objects apartment-bound; server threads carry plain data and call
   TSF through `ITfContext::RequestEditSession` / `ITfEditSession`.

Guarantee summary:

| Property | fcitx5 D-Bus frontend | IBus |
|---|---|---|
| Client disconnect reaps session | Yes: service watcher deletes context | Yes: `BusConnection` close destroys context |
| Explicit destroy | `DestroyIC`, sender-checked | Generic `Service.Destroy`, fire-and-forget |
| Daemon loss visible | Missing owner / connection loss; no in-repo client reconnect | `disconnected` signal; proxies destroyed |
| Reconnect | Not in repo | Socket monitor/portal watch triggers async reconnect |
| Key output ordering | Batch reply `a(uv)b`; FIFO `EventDispatcher` | No seq/ack; async engine-set race documented |
| Engine crash isolation | No: in-process addon | Yes: separate process; optional restart |
| Restart policy | None in core | Child watch + `component->restart` flag; default unverified |
| Relevant tests | Dispatcher FIFO/context validity; IC blocking/lifecycle | IC async create success/failure; engine proxy cancellation/timeout only |
