// client_lib.h -- RPC client helpers shared by client_poc.exe and tests_poc.exe.
#pragma once
#include <windows.h>
#include <rpc.h>
#include <rpcdce.h>
#include <string>

// A bound + authenticated client channel to the PoC server.
struct PocClient {
  RPC_BINDING_HANDLE binding = nullptr;
  std::wstring wstrBinding;   // kept for rebind (R11)
  std::wstring principal;     // SPN used for mutual auth, may be empty
  bool mutualAuth = false;    // true if a server principal name was requested
};

// Build the ncalrpc string binding for an endpoint. No network address: local.
std::wstring PocMakeStringBinding(const wchar_t* endpoint);

// Create + optionally authenticate a binding. On ncalrpc the transport already
// guarantees PKT_PRIVACY and same-session isolation; we still set WINNT auth
// explicitly so the server can read the caller principal, and request mutual
// auth when `serverPrincipal` is non-empty (R? / identity experiments).
RPC_STATUS PocClientOpen(PocClient* c,
                         const wchar_t* endpoint,
                         const wchar_t* serverPrincipal /*nullable*/);

// Free binding + state.
void PocClientClose(PocClient* c);

// BlockingOp with a CLIENT-SIDE watchdog: issue the synchronous call on a
// worker thread, return after timeoutMs. The worker is detached (never
// TerminateThread) and may still complete server-side; this models "cancel is
// a request, not a stop" without claiming a true RpcAsyncCancelCall path.
// finished receives the server's serverFinished value when the call completes.
// Returns: 0 completed, 1 timed-out-then-cancelled (and server still ran),
//          2 cancelled-with-abort (server may not have run), <0 RPC error.
int PocClientBlockingOpTimeout(PocClient* c,
                               long mode,
                               unsigned long waitMs,
                               unsigned long timeoutMs,
                               bool abortive,
                               long* serverFinished);
