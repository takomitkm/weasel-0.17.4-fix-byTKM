// poc_common.h -- shared contract between the PoC server, client, and tests.
// These values mirror the production named-pipe protocol so the comparison in
// README is grounded in real numbers, not invented ones.
#pragma once

#include <windows.h>
#include <rpc.h>
#include <rpcdce.h>

// Interface UUID / version and endpoint MUST match WeaselRpcPoc.idl. The
// production pipe name is "\\\\.\\pipe\\<user>\\WeaselNamedPipe" (WeaselIPC.h);
// the PoC deliberately uses a distinct, non-production endpoint.
#define POC_ENDPOINT L"WeaselRpcPoc"
#define POC_PROTSEQ  L"ncalrpc"

// WEASEL_IPC_PROTOCOL_VERSION == 1 (include/WeaselIPC.h). Carried on the wire
// so the typed handshake replaces the "protocol.version=" response line.
#define POC_PROTOCOL_VERSION 1

// Application-level error codes returned in *errorCode out-params (kept
// separate from RPC runtime status so transport vs business errors never blur).
enum PocErrorCode : long {
  POC_OK = 0,
  POC_E_FORBIDDEN = 1,      // caller identity rejected (per-call check)
  POC_E_BADARG = 2,         // business-level parameter rejected
  POC_E_NOSUCHSESSION = 3,  // unknown session id
  POC_E_MAINTENANCE = 4,    // server in maintenance / disabled
};

// BlockingOp modes (async control for timeout/cancel tests A-E).
enum PocBlockingMode : long {
  POC_BLOCK_IMMEDIATE = 0,
  POC_BLOCK_HANG_IGNORE_CANCEL = 1,
  POC_BLOCK_POLL_TESTCANCEL_ABORT = 2,
  POC_BLOCK_HANG_COMPLETE_AFTER_CANCEL = 3,
};

// The exact interface UUID string, for any place that needs it without the
// MIDL-generated header.
#define POC_INTERFACE_UUID_STR "9a9e1f37-6c2e-4f2a-9b7d-5e8f0c1a2b34"

// Shared file-backed state layout so tests_poc can read what server_poc wrote
// (R18 side-effect-then-crash evidence). Keep this in sync with server_poc.cpp.
struct PocState {
  long sessionCount;
  long commitCount;
};
