# Weasel IPC recovery design (PR E, design only)

Status: **design for review — no implementation in this PR.**
Baseline: PR chain `ipc/response-error-propagation` (A) →
`ipc/protocol-version-gate` (B) → `ipc/unified-fault-reporting` (C) →
`tsf/edit-session-hresult` (D). Companion audit:
`docs/ipc-hardening-audit.md` (defects D6–D9).

## 1. Goals and non-goals

Goals:

1. After a pipe failure, server hang, server exit or restart, the client
   resumes IPC automatically — without user-visible degradation beyond the
   unavoidable one missed event.
2. The TSF callback thread is **never** blocked waiting for a reconnect, a
   retry sleep or a server restart.
3. Failure counting and recovery decisions live in **one module**; the
   parser/deserializer (PR A/B) and the fault reporter (PR C) stay
   decision-free.

Non-goals:

1. No change to the wire protocol.
2. No automatic WeaselServer relaunching from the client (that stays with the
   installer / IME lifecycle: the server is restarted by its own
   maintenance path, not by every host process).
3. No retry of the *business request itself* beyond the single inline
   reconnect `_Send` already does — a re-sent keystroke must never double-commit.

## 2. Current state (what exists, what is missing)

- `PipeChannel::_Send` retries once after `_Reconnect()` — inline, on the
  calling (TSF) thread, unbounded in time (`include/PipeChannel.h`).
- `ClientImpl::_SendMessage` catches pipe errors, returns 0; PR C reports
  them as `PipeError`.
- #1914 (open, Wujidadi) adds **bounded waits**: OVERLAPPED `_WaitIo` with
  `kClientIoTimeoutMs = 500` (keystroke path) and `kClientFocusTimeoutMs = 25`
  (focus path), plus a tray thread. PR E builds on those primitives instead
  of inventing new ones.
- Nothing counts consecutive failures, nothing half-open probes, nothing
  stops a permanently dead server from being re-dialed on every keystroke
  (today each failed keystroke costs a connect attempt + 2 pipe timeouts).

## 3. Failure taxonomy → classification

| Observation | Detected by | Class | State effect |
|---|---|---|---|
| One malformed/truncated response | PR A/B parser result | `ProtocolError`/`DeserializeError` | none (single bad response must **not** trip anything) |
| `protocol.version` mismatch | PR B gate | `ProtocolVersionMismatch` | `Degraded` — persistent pairing problem, not transient |
| Write/read fails, reconnect succeeds | `_Send` catch + retry | `PipeError` | `Degraded` |
| Repeated failures within window | recovery module counter | — | threshold → `Open` |
| Timeout with no server response | #1914 `_WaitIo` timeout | `PipeError` | threshold → `Open` |
| Server process exited | connect fails ERROR_FILE_NOT_FOUND / ERROR_PIPE_BUSY storm | `PipeError` | straight to `Open` (fast-fail) |
| Server back but version mismatched | PR B gate on probe | `ProtocolVersionMismatch` | stay `Open` for this server generation |

## 4. State machine

States: `Healthy`, `Degraded`, `Open`, `HalfOpen`, `Recovering`.

```
Healthy --(N failures in W)--> Degraded --(threshold reached)--> Open
Healthy/Degraded --(server exit detected)--> Open
Open --(cooldown elapsed)--> HalfOpen --(probe ok)--> Recovering --(M ok)--> Healthy
HalfOpen --(probe failed)--> Open (cooldown restarts)
Degraded --(M ok responses)--> Healthy
```

### Transition table

| # | From | Event | To | Side effects |
|---|---|---|---|---|
| T1 | Healthy | 1–N-1 faults in window W | Healthy | counters only |
| T2 | Healthy | N faults in W (default N=3, W=5 s) | Degraded | report `Degraded` once |
| T3 | Degraded | threshold faults in W (default 6) | Open | stop dialing per-request |
| T4 | Healthy/Degraded | connect fails with "server absent" 2× | Open | fast-fail, skip per-request dials |
| T5 | Open | cooldown elapsed (default 2 s) **and** probe worker idle | HalfOpen | one background probe |
| T6 | HalfOpen | probe handshake ok (Echo + version line == ours) | Recovering | |
| T7 | Recovering | 3 consecutive ok responses | Healthy | report recovery once |
| T8 | HalfOpen | probe failed (any reason) | Open | cooldown restarts |
| T9 | Degraded | 3 consecutive ok responses | Healthy | |
| T10 | Open | version-gate says Unsupported on probe | Open | cooldown ×4 (pairing broken; do not hammer) |
| T11 | any | user types while Open | (state unchanged) | request returns "not eaten" immediately — see §6 |
| T12 | Open | server restart detected by probe | HalfOpen → Recovering | |

Window W and counters use the monotonic tick (`GetTickCount64`); all state
mutators are `std::atomic` + CAS so TSF threads never take a lock (PR C's
reporter pattern).

### Classification of "single invalid response"

A deserialize error (PR A) or one malformed response must **not** move the
state machine: the PR A/B machinery already fails that response cleanly.
Only *transport-level* faults (PipeError/timeouts) count toward T2/T3. This
is the explicit answer to "不能因为一次反序列化错误就永久熔断 IPC".

## 5. Threading model

```
TSF thread(s)                background worker (1 per ClientImpl)
-----------                  -----------------------------------
ProcessKeyEvent ──► state Open? ──yes──► return 0 (fast, ~µs)
      │ no                             ▲
      ▼                                │ probe
   pipe transact (bounded by #1914)    │
      │ timeout/fail ──► record fault ─┤ (CAS state)
      │ ok ─────────► record success   │
                                       │ sleeps on a manual-reset event,
                                       │ interrupted on Disconnect()
FocusIn/Out ──► same gate (25 ms cap already bounds this path)
```

- The worker owns the probe (connect + Echo + version check), bounded by the
  #1914 timeouts, and is cancellable: a `Disconnect()` (session end, DLL
  unload) sets the stop event; every wait uses it.
- The worker is created lazily on the first `Degraded` transition and joined
  from `Disconnect()` — never from a TSF callback.
- No TSF callback ever sleeps, waits on the worker, or retries.

## 6. Behaviour during user input (keystrokes)

- `Open`: `ProcessKeyEvent` returns 0 immediately ("not eaten") so the
  keystroke reaches the app as raw text instead of hanging the caret. The
  user sees a dead IME for ≤ cooldown+probe time (worst case ~2.5 s at
  defaults) instead of a hung keystroke (today's cost: up to 2 pipe timeouts
  per keystroke, forever).
- `Degraded`: keystrokes still go through (bounded 500 ms), because a
  degraded-but-alive server loses user text if skipped.
- Composition state: entering `Open` does NOT end the TSF composition locally
  (that would drop the user's buffer); the next `Recovering→Healthy` response
  resynchronises via the existing `DoEditSession` flow.

## 7. Recovery success conditions

Probe = `Connect` + `Echo`(session_id round-trip) + response version gate
== `Valid && == WEASEL_IPC_PROTOCOL_VERSION`. Echo alone can pass against a
stale-versioned server — the version gate is what makes `Recovering` honest
about speaking the same dialect (the half-install scenario #1985 was built
for).

## 8. Test matrix

| Test | Level | Where |
|---|---|---|
| T1–T12 transition table (inject fault ticks + fake clock) | unit | new `test/TestIpcRecovery` (state machine is a pure module, clock injectable) |
| N-fault threshold does not trip on 1–2 deserialize errors (PR A classes) | unit | same file |
| Concurrent fault records: no torn state, single Open entry | unit | same file (std::thread hammer, PR C pattern) |
| Probe against live pipe server: restart server mid-test | CI (windows-2022) | new CI step: start a stub named-pipe server, kill it, assert Open→HalfOpen→Recovering |
| Probe against version-mismatched stub server | CI | stub sends `protocol.version=999`; assert Open stays + `ProtocolVersionMismatch` |
| Keystroke-while-Open returns "not eaten" with no pipe dial | CI | stub + timing assert (< 50 ms) |
| Real WeaselServer restart during typing | VM (school machine / manual) | NOT CI-able: needs the real server + TSF host |
| Long-run soak: 1 h typing loop with random server kills | VM | manual |

## 9. Open questions for design review

1. Defaults: N=3, W=5 s, threshold=6, cooldown=2 s, recovering=3 — too
   aggressive? The 500 ms keystroke budget from #1914 argues for fast-fail
   (T4) being the dominant path.
2. Should `Open` also short-circuit `FocusIn/Out` entirely (skip the 25 ms
   capped calls)? They are cheap but each still allocates a pipe attempt.
3. Server relaunch: WeaselServer has a maintenance/autostart path via the
   IME; out of scope here — confirm reviewers agree.
4. Does anything besides the TSF client share `ClientImpl`'s channel state
   (Deployer tools connect transiently and are excluded from this module)?
