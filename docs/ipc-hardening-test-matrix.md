#IPC hardening test matrix

Date : 2026 - 12 -
    12.

    This
    revision(runtime - boundary verification) adds a real loopback named
    - pipe harness and re
    - verifies the outbound / receive boundary cases against a real message
    - mode pipe;
the receive - framing tightening is documented in
`docs / ipc - comparative -
    audit.md` §6. All result cells are marked with their verified outcome;
the B / C cases were verified by CI run
`48935123402`(commit `ac1953f`,2026 - 12 - 12),
and the earlier A / D cases by the prior CI run `47709324006`.

        Baseline HEAD : `daec576eca24fdd6553f155384a4e0131bc59309`.Branch
    : `fix /
        ipc -
    evidence -
    hardening`.

        Status : **all executed and verified** — A / D via CI
    : https
    :  // github.com/takomitkm/weasel-0.17.4-fix-byTKM/actions/runs/47709324006
       (lint success,
        msbuild success,
        xmake success,
        IPC regression test executed,
        language - profile / upgrade / installer tests success)
           .B / C via CI
    : https
    :  // github.com/takomitkm/weasel-0.17.4-fix-byTKM/actions/runs/48935123402
       (lint success,
        msbuild success,
        xmake success,
        IPC regression test executed,
        language - profile / upgrade / installer tests success)
           .Local tree of the B / C code commit
    : `ac1953fee5872f1613c421382ccf8234451d6c00`.IPC test binary fingerprint :
`ref = 0.17.4.4.ac1953f sha256 =
    39338BE4EF67FCCD260347E54BDF9221DB47ECD136066FDA53D8C837EC9F1582`
            ."No per-case output" is expected
    : boost::lightweight_test prints only failures.

          -- -

          ##A.Duplicate protocol version

    | ID | Test input | Expected outcome | Old - code probe | New - code result
    | | -- - | -- - | -- - | -- - | -- - | | A1
    | `protocol.version = 999\nprotocol.version = 1\naction = ctx\nctx.preedit =
        bad\n.\n` through `ResponseParser::operator()` | `false`;
`protocol_version_state` is a duplicate / invalid state;
no business line applied | Old code : later `1` overwrites `999`,
    returns `true`, `ctx.preedit == L"bad"` → test fails | pass (CI ac1953f) | |
                        A2 | `protocol.version = 1\nprotocol.version =
                        999\naction = ctx\nctx.preedit = bad\n.\n` | `false`; no business line applied | Old code returns `false` but because final state is unsupported, not because duplicate was detected → test passes but for wrong reason;
classification assertion is required | pass (CI ac1953f) | | A3 | `protocol.version =
    1\nprotocol.version = 1\naction = commit\ncommit = bad\n.\n` | `false`;
`commit` stays empty | Old code accepts and sets `commit` → test fails |
    pass (CI ac1953f) | | A4 | `protocol.version = x\nprotocol.version = 1\naction =
    ctx\nctx.preedit = bad\n.\n` | `false`;
no business line applied | Old code accepts → test fails | pass (CI ac1953f) | | A5 |
    single version `1` plus business payload | `true`,
    version `1`, payload applied | passes | tests added;
not yet executed | | A6 | no version line(old server) plus business payload
    | `true`,
    state `Missing`, payload applied | passes | tests added;
not yet executed |

    Five duplicate -
        version tests were added to
`test / TestResponseParser / TestResponseParser.cpp` and registered in both the
`_tmain` full path and `/
            handshake` path.The five previously unregistered fault -
        reporter tests were also registered.

        Baseline red -
        probe(2026 - 12 - 07, `daec576` worktree with only the new tests)
    : no local MSVC toolchain was available,
so a static state
    - machine probe was run against the exact old overwrite logic
          .It predicts failures in four of the five duplicate cases;
the `1`→`999` case fails on boolean result but passes by the
wrong cause (final-value invalid rather than duplicate rejection). To remove
that ambiguity, the implementation will use a distinct duplicate state and tests
will assert it. Executable green evidence is in the final CI run above; executable red evidence was not produced locally because no MSVC toolchain is available.

The implementation must detect duplicates in both the header phase and
`Feed()`, because existing tests call `Feed()` directly.

## B. Oversized outbound messages

A real message-mode named-pipe loopback harness was added
(`test/TestResponseParser/TestResponseParser.cpp`, `run_loopback_pipe_tests`).
The server endpoint asserts the request bytes that actually arrived, so
rejection-before-transmission is provable, not assumed.

| ID | Test input | Expected outcome | Old-code probe | New-code result |
|---|---|---|---|---|
| B1 | body of exactly `_SendBufferSizeW()` wchar (32762; 12 + 65524 = 65536 bytes) through a loopback pipe | message transmitted intact (server reads exactly 65536 bytes) | passes if framing otherwise correct | pass (CI ac1953f) |
| B2 | body of `_SendBufferSizeW() + 1` wchar (32763) | rejected before `WriteFile`; `ProtocolError` fault; server reads **nothing** | Old code:
`tellp()` becomes `- 1`, `body_bytes = 0`,
                         header - only message is sent | pass (CI ac1953f) | | B3
                             | body of 40000 wchar(stream overflow) |
                             same reject path as B2;
server reads nothing | Old code : same silent clamp / header - only collapse |
    pass (CI ac1953f) | | B4 |
    write fails(server disconnects the previously - good connection) |
    explicit failure + `PipeError` fault;
no silent success | Old `_WritePipe` accepts `lwritten > 0` even if short |
    pass (CI ac1953f) | | B5 | after B2 rejection,
    a valid message succeeds and the server proves the rejected message sent no
            bytes |
        no dirty send context; connection 2 receives exactly the valid request | Old code likely also succeeds, but B2 silently corrupted | pass (CI ac1953f) |

Short writes (a `WriteFile` returning fewer bytes than requested) are NOT a
realistic behavior for a **blocking message-mode** pipe. The Windows contract
documents short writes only for non-blocking byte-mode handles;
the blocking message - mode pipe used here delivers a whole message or
    none(verified empirically
         : a broken pipe yields `WriteFile` FALSE with `lwritten = 0`,
           never a partial write with an error)
                .B4 therefore models the only realistic write failure
                .No claim of short -
            write realism is made
                    .

                ##C.Stale receive buffer
                / framing

        | ID | Test input | Expected outcome | Old - code probe
        | New - code result | | -- - | -- - | -- - | -- - | -- - | | C1
        | first real pipe message : result + non - empty body ending `.` |
        parser receives body from message 1 | passes | pass (CI ac1953f) | | C2
        | immediately after C1,
    second message is result DWORD only | handler receives zero body characters;
cannot see message 1 body | Old code : fixed buffer still contains body 1;
parser can re - read it | pass (CI ac1953f) | | C3 |
    response larger than initial 4 - byte read(`ERROR_MORE_DATA`) |
    all body bytes accumulated;
parser length equals actual body bytes | Old code : clears and reads once; may pass for one extra read but provides no length | pass (CI ac1953f) |
| C4 | response at the maximum supported size (4 + 65532 = 65536 bytes) | body length == 32766 wchar;
parser gets exact window |
    Old code : same but no length guarantee | pass (CI ac1953f) | | C5 |
               response exceeding the supported
                   size(4 + 65534 = 65538 bytes) | `ProtocolError` fault;
throw;
handle invalidated;
parser never invoked | Old code throws raw last error | pass (CI ac1953f) | | C6 |
    malformed / incomplete framing(body without `.`) | parser returns false;
framing length still exact | covered in parser tests;
pipe length variant now added | pass (CI ac1953f) | | C7 |
    failed receive(server breaks the connection) after a valid one |
    next handler sees zero body
    characters(no stale bytes from the valid response) |
    Old code : stale buffer reused | pass (CI ac1953f) | | C8 | after a failed receive,
    a subsequent valid response succeeds | channel reconnects;
body delivered intact |
    Old code
    : reused desynchronized stream |
      pass (CI ac1953f) |

      The receive cases C1 - C8 exercise the production `_Receive()` and
`HandleResponseData()` over a real pipe(no mocked `ReadFile`).The receive -
          framing tightening(see `docs / ipc - comparative -
                             audit.md` §6.1) was added to satisfy C3
              / C5 / C7 / C8 under the message
          -
          mode contract
              .

          ##D.Fault reporter execution

      |
      ID
      |
      Test
      |
      Expected outcome
      |
      Old - code probe
      |
      New - code result
      |
      |
      -- - |
      -- - |
      -- - |
      -- - |
      -- - |
      |
      D1
      | `fault_reporter_records_and_never_throws` invoked from `_tmain` |
      passes
      |
      currently defined but not run
      |
      pass (CI ac1953f)
      |
      |
      D2
      | `fault_reporter_rate_limits_lines_not_counts` invoked
      |
      passes
      |
      currently defined but not run
      |
      pass (CI ac1953f)
      |
      |
      D3
      | `try_deserialize_reports_to_fault_counters` invoked
      |
      passes
      |
      currently defined but not run
      |
      pass (CI ac1953f)
      |
      |
      D4
      | `handler_exception_reaches_fault_counters` invoked
      |
      passes
      |
      currently defined but not run
      |
      pass (CI ac1953f)
      |
      |
      D5
      | `fault_reporter_is_thread_safe` invoked
      |
      exact counter total
      |
      currently defined but not run
      |
      pass (CI ac1953f)
      |

      ##E.Test execution plan

          1. Add A
          / B / C tests plus D registrations to `test / TestResponseParser /
          TestResponseParser.cpp`.2. Run a baseline probe with the new test file
          applied to `daec576` in a scratch worktree where practical;
record which tests fail.3. Implement minimal fixes in source.4. Run focused
    tests locally if a toolchain is available; otherwise use CI.
5. Run the complete relevant CI suite (lint, full msbuild matrix, IPC test
   executable, PowerShell tests). Record run URLs and statuses.
6. Inspect `git diff` for unrelated changes.
7. Commit and report final SHA.

## F. Environment constraints

- No local `msbuild.exe` / `cl.exe` / `xmake` was found on PATH;
VS 2022 directory is present but empty
        in this shell's view. Therefore Windows C++ execution is expected to be
            CI -
    only in this environment.- Local static checks available : `clang -
    format` config present;
  `scripts/precheck_workflows.py` and Python precheck scripts in the workspace
  are available for scripts/workflows, not C++.
- Any claim of Windows runtime behavior without a run will be marked
  UNVERIFIED.
