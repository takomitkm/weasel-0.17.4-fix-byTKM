// client_lib.cpp -- implementation of PocClient helpers.
#include "client_lib.h"
#include "poc_common.h"
#include "WeaselRpcPoc.h"   // generated: typed client stubs incl. async BlockingOp
#include <stdio.h>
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
  if (serverFinished)
    *serverFinished = -1;
  RPC_ASYNC_STATE as;
  memset(&as, 0, sizeof(as));
  RPC_STATUS st = RpcAsyncInitializeHandle(&as, sizeof(as));
  if (st != RPC_S_OK)
    return -(int)st;

  // Event notification: set NotificationType + u.hEvent only. The Event,
  // Size, Signature, Lock, StubInfo, RuntimeInfo members are runtime-owned
  // (RpcAsyncInitializeHandle / RPC_ASYNC_STATE doc).
  as.NotificationType = RpcNotificationTypeEvent;
  as.u.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!as.u.hEvent)
    return -1;

  long finishedLocal = 0;
  // The generated stub for a [async] IDL procedure whose return type is void
  // returns void; failures arrive as RPC exceptions. Guard the call with SEH
  // and capture the exception code as the RPC status.
  DWORD callException = 0;
  __try {
    BlockingOp(&as, c->binding, mode, waitMs, &finishedLocal);
  } __except ((callException = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER)) {
    if (callException != 0) {
      CloseHandle(as.u.hEvent);
      return -(int)callException;
    }
  }

  DWORD wait = WaitForSingleObject(as.u.hEvent, (DWORD)timeoutMs);
  int result;
  if (wait == WAIT_TIMEOUT) {
    // The call has not returned; cancel it. Cancel is a *request*: it does not
    // stop server execution (see README R15/R16/R18). Abortive drops the call
    // without waiting; non-abortive still needs CompleteCall to finalize.
    RPC_STATUS cs = RpcAsyncCancelCall(&as, abortive ? TRUE : FALSE);
    (void)cs;
    RPC_STATUS pst = RpcAsyncCompleteCall(&as, NULL);
    // After cancel, CompleteCall returns RPC_S_CALL_CANCELLED (or OK); either
    // way the lifecycle is finalized. We classify purely by the abortive flag.
    (void)pst;
    result = abortive ? 2 : 1;
  } else {
    // Completed normally: finalize to fetch out-params.
    RPC_STATUS pst = RpcAsyncCompleteCall(&as, NULL);
    if (pst != RPC_S_OK)
      result = -(int)pst;
    else {
      if (serverFinished)
        *serverFinished = finishedLocal;
      result = 0;
    }
  }
  CloseHandle(as.u.hEvent);
  return result;
}
