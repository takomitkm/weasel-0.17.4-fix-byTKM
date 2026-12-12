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

// Async BlockingOp with a client watchdog: issue the call, wait up to
// timeoutMs; if it does not complete, RpcAsyncCancelCall and report the outcome.
// finished receives the server's serverFinished value when the call completes.
// Returns: 0 completed, 1 timed-out-then-cancelled (and server still ran),
//          2 cancelled-with-abort (server may not have run), <0 RPC error.
int PocClientBlockingOpTimeout(PocClient* c,
                               long mode,
                               unsigned long waitMs,
                               unsigned long timeoutMs,
                               bool abortive,
                               long* serverFinished);
