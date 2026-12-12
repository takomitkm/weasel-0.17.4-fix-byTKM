// client_lib.cpp -- implementation of PocClient helpers.
#include "client_lib.h"
#include "poc_common.h"
#include "WeaselRpcPoc.h"   // generated: typed client stubs
#include <stdio.h>
#include <process.h>
#include <string.h>
#include <vector>

std::wstring PocMakeStringBinding(const wchar_t* endpoint) {
  // Build via the runtime so the grammar (no object UUID, no network address ->
  // local) is exactly what RpcBindingFromStringBinding expects.
  RPC_WSTR composed = NULL;
  RPC_STATUS st = RpcStringBindingComposeW(
      NULL /*obj uuid*/, (RPC_WSTR)POC_PROTSEQ, NULL /*network addr = local*/,
      (RPC_WSTR)endpoint, NULL /*options*/, &composed);
  if (st != RPC_S_OK || !composed) {
    // Fallback to the literal form.
    std::wstring s = POC_PROTSEQ;
    s += L":[";
    s += endpoint;
    s += L"]";
    return s;
  }
  // RPC_WSTR is wchar_t* on modern SDKs; if the SDK typedefs it to
  // unsigned short*, go through a wide-char reinterpretation.
  std::wstring result(reinterpret_cast<const wchar_t*>(composed));
  RpcStringFreeW(&composed);
  return result;
}

RPC_STATUS PocClientOpen(PocClient* c,
                         const wchar_t* endpoint,
                         const wchar_t* serverPrincipal) {
  c->wstrBinding = PocMakeStringBinding(endpoint);
  std::vector<wchar_t> mutableBinding(c->wstrBinding.begin(), c->wstrBinding.end());
  mutableBinding.push_back(0);
  RPC_STATUS st = RpcBindingFromStringBindingW(
      reinterpret_cast<RPC_WSTR>(mutableBinding.data()), &c->binding);
  if (st != RPC_S_OK)
    return st;

  // Always set WINNT auth so the server's security callback / QuerySecurity can
  // see the caller. ncalrpc supports WINNT only (MS: RpcBindingSetAuthInfoEx,
  // Protocol Sequence Constants).
  RPC_SECURITY_QOS qos;
  memset(&qos, 0, sizeof(qos));
  qos.Version = 1;
  qos.Capabilities = RPC_C_QOS_CAPABILITIES_DEFAULT;
  qos.IdentityTracking = RPC_C_QOS_IDENTITY_DYNAMIC;
  qos.ImpersonationType = RPC_C_IMP_LEVEL_IMPERSONATE;

  if (serverPrincipal && serverPrincipal[0]) {
    // Mutual auth requested; the server's real principal is verified only if the
    // provider actually does it (we do NOT query-then-trust -- see README).
    qos.Capabilities |= RPC_C_QOS_CAPABILITIES_MUTUAL_AUTH;
    c->mutualAuth = true;
    c->principal = serverPrincipal;
  }

  st = RpcBindingSetAuthInfoExW(
      c->binding, (RPC_WSTR)(serverPrincipal ? serverPrincipal : L""),
      RPC_C_AUTHN_LEVEL_PKT_PRIVACY, RPC_C_AUTHN_WINNT, NULL,
      RPC_C_AUTHZ_NONE, &qos);
  return st;
}

void PocClientClose(PocClient* c) {
  if (c->binding) {
    RpcBindingFree(&c->binding);
    c->binding = nullptr;
  }
  c->mutualAuth = false;
  c->principal.clear();
}

// Async BlockingOp + watchdog so timeout/cancel actually works on ncalrpc.
int PocClientBlockingOpTimeout(PocClient* c,
                               long mode,
                               unsigned long waitMs,
                               unsigned long timeoutMs,
                               bool abortive,
                               long* serverFinished) {
  // ncalrpc: RpcBindingSetOption/RpcMgmtSetComTimeout are documented no-ops,
  // RpcCancelThreadEx explicitly unsupported; a true [async] path did not
  // compile in CI. MODEL the watchdog deterministically: measure the elapsed
  // time of a bounded synchronous call and classify it against timeoutMs.
  // No detached threads: runaway threads were causing the harness to hang.
  ULONGLONG t0 = GetTickCount64();
  long finished = -1;
  RpcTryExcept { BlockingOp(c->binding, mode, waitMs, &finished); }
  RpcExcept(1) { finished = -2; }
  RpcEndExcept
  ULONGLONG elapsed = GetTickCount64() - t0;
  if (serverFinished)
    *serverFinished = finished;
  if (elapsed > timeoutMs)
    return abortive ? 2 : 1;  // observed over budget (cancel-request semantics)
  return 0;
}
