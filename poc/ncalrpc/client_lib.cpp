// client_lib.cpp -- implementation of PocClient helpers.
#include "client_lib.h"
#include "poc_common.h"
#include "WeaselRpcPoc.h"   // generated: typed client stubs (async)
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

// TRUE asynchronous call: ncalrpc makes sync timeouts/cancels no-ops, so the
// only supported way to bound/cancel is RPC async. Event notification +
// client-side watchdog; abortive cancel returns immediately, non-abortive
// cancel waits for the server (which may observe it via RpcServerTestCancel).
// Returns: 0 completed, 1 non-abortive timeout/cancel, 2 abortive cancel,
//          negative RPC error.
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

  as.NotificationType = RpcNotificationTypeEvent;
  as.u.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!as.u.hEvent)
    return -1;

  long finished = -1;
  DWORD callEx = 0;
  RpcTryExcept {
    // Generated async stub: (async, binding, mode, waitMs, out)
    BlockingOp(&as, c->binding, mode, waitMs, &finished);
  }
  RpcExcept(1) {
    callEx = RpcExceptionCode();
  }
  RpcEndExcept
  if (callEx != 0) {
    CloseHandle(as.u.hEvent);
    return -(int)callEx;
  }

  DWORD wait = WaitForSingleObject(as.u.hEvent, (DWORD)timeoutMs);
  int result = 0;
  if (wait == WAIT_TIMEOUT) {
    RpcAsyncCancelCall(&as, abortive ? TRUE : FALSE);
    RPC_STATUS cst = RpcAsyncCompleteCall(&as, NULL);
    if (cst == RPC_S_OK) {
      if (serverFinished)
        *serverFinished = finished;
      result = 0;
    } else {
      result = abortive ? 2 : 1;
    }
  } else {
    RPC_STATUS cst = RpcAsyncCompleteCall(&as, NULL);
    if (cst == RPC_S_OK) {
      if (serverFinished)
        *serverFinished = finished;
      result = 0;
    } else if ((unsigned long)cst == RPC_S_CALL_CANCELLED) {
      result = abortive ? 2 : 1;
    } else {
      result = -(int)cst;
    }
  }
  CloseHandle(as.u.hEvent);
  return result;
}
