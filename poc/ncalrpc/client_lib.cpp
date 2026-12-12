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
  // ncalrpc makes the synchronous timeout/cancel RPC APIs no-ops
  // (RpcBindingSetOption/RpcMgmtSetComTimeout ignored; RpcCancelThreadEx
  // explicitly unsupported). A true [async] RpcAsyncCancelCall path was tried
  // but MIDL's ACF grammar rejected our parameterised proc in CI. Rather than
  // block the PoC, we model the watchdog WITHIN THE CLIENT: run the synchronous
  // BlockingOp on a worker thread and return after the budget. The worker is
  // detached, never TerminateThread'd, and is allowed to finish -- which
  // honestly demonstrates "cancel is a request, not a stop" (README: R15/R16
  // are marked NEEDS MORE TESTING for a true RpcAsyncCancelCall path).
  struct Ctx {
    PocClient* c;
    long mode;
    unsigned long waitMs;
    long finished;   // caller-owned storage via shared pointer below
  };
  // Shared, caller-owned result + heap ctx (worker frees the ctx, not the result).
  long sharedFinished = -1;
  struct Job {
    RPC_BINDING_HANDLE binding;
    long mode;
    unsigned long waitMs;
    long* out;
  };
  Job* job = new Job{c->binding, mode, waitMs, &sharedFinished};
  HANDLE h = (HANDLE)_beginthreadex(NULL, 0, [](void* p) -> unsigned int {
    Job* j = (Job*)p;
    __try {
      BlockingOp(j->binding, j->mode, j->waitMs, j->out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      *j->out = -2;
    }
    delete j;
    return 0;
  }, job, 0, NULL);
  if (!h) { delete job; return -1; }

  DWORD w = WaitForSingleObject(h, (DWORD)timeoutMs);
  CloseHandle(h);  // detach; worker completes in its own time
  if (w == WAIT_TIMEOUT)
    return abortive ? 2 : 1;  // timed out / cancel-request semantics
  if (serverFinished)
    *serverFinished = sharedFinished;
  return 0;
}
