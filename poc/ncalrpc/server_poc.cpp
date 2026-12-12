// server_poc.cpp -- ncalrpc RPC server for the PoC. Independent process from
// the client and the test harness; communicates only over ncalrpc.
//
// Security model (grounded in the MS Learn gate, see README):
//   - ncalrpc transport gives kernel-level same-logon-session isolation and
//     always authenticates at PKT_PRIVACY; that is NOT an access decision.
//   - Access control is enforced by the interface security callback installed
//     via RpcServerRegisterIfEx: it rejects calls whose client token user SID
//     differs from the server's own user SID (same-user only) and rejects null
//     sessions. Endpoint security descriptors are deliberately NOT used (MS:
//     "Do Not Use Endpoint Security").
//   - Per-manager business checks (session existence, requestId dedup) still
//     run: the callback is interface-scoped and per-session, NOT per-call.
//
// Modes (CLI):
//   --endpoint <name>   override endpoint (default WeaselRpcPoc)
//   --v2-server         register the version(2.0) interface instead of 1.0 (R9)
//   --state <file>      file-backed counters so side effects survive restart/
//                       crash (R11, R18)
//   --commit-kill-first commit side effect then ExitProcess before the reply,
//                       modeling "executed but response lost" (R18c)
//   --print-status      after registering, print REGISTERED / DUP_ENDPOINT so
//                       the harness can assert endpoint-conflict (R13)

#include <windows.h>
#include <rpc.h>
#include <rpcdce.h>
#include <rpcasync.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <new>

#include "WeaselRpcPoc.h"
#include "WeaselRpcPocV2.h"   // PingV2 manager prototype (R9)
#include "poc_common.h"

// ---- globals (declared early: identity helpers below reference them) ------
static PSID g_selfSid = nullptr;   // server's own user SID
static DWORD g_selfPid = 0;
static BOOL g_printStatus = FALSE;
static BOOL g_v2Server = FALSE;
static BOOL g_commitKillFirst = FALSE;

// ---- client-side identity: the caller's real account, verified per call ----
// We impersonate the CURRENT call and compare its user SID to the server's own.
// Same user -> allowed; different local user -> denied (R14). Re-checked in
// EVERY manager because the interface callback fires only on first interface
// use, not per call (per the design rule: never rely on the callback alone for
// per-request authorization). Impersonation (not OpenProcess(ClientPID)) is the
// documented way to read the caller token and avoids cross-user handle-access
// subtleties.
static bool client_is_self() {
  if (RpcImpersonateClient(NULL) != RPC_S_OK)
    return false;  // cannot even get the caller token -> reject (never proceed)
  BOOL allowed = FALSE;
  HANDLE tok = NULL;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, FALSE, &tok)) {
    DWORD needed = 0;
    GetTokenInformation(tok, TokenUser, NULL, 0, &needed);
    if (needed) {
      PTOKEN_USER tu = (PTOKEN_USER)malloc(needed);
      if (tu && GetTokenInformation(tok, TokenUser, tu, needed, &needed) &&
          g_selfSid) {
        allowed = EqualSid(tu->User.Sid, g_selfSid) ? TRUE : FALSE;
      }
      free(tu);
    }
    CloseHandle(tok);
  }
  RpcRevertToSelf();
  return allowed == TRUE;
}
static void require_self_or_raise() {
  if (!client_is_self())
    RpcRaiseException((DWORD)RPC_S_ACCESS_DENIED);
}

// ---- MIDL-generated ifspec + manager declarations ------------------------
extern "C" RPC_IF_HANDLE WeaselRpcPoc_v1_0_s_ifspec;
// For the version-mismatch experiment:
extern "C" RPC_IF_HANDLE WeaselRpcPocV2_v2_0_s_ifspec;

// ---- file-backed counters -------------------------------------------------
// PocState layout is in poc_common.h so the test harness can read the same file.
static const wchar_t* g_stateFile = nullptr;

static bool state_load(PocState* s) {
  s->sessionCount = 0;
  s->commitCount = 0;
  if (!g_stateFile)
    return false;
  FILE* f = _wfopen(g_stateFile, L"rb");
  if (!f)
    return false;
  bool ok = (fread(s, sizeof(*s), 1, f) == 1);
  fclose(f);
  return ok;
}
static void state_save(const PocState* s) {
  if (!g_stateFile)
    return;
  FILE* f = _wfopen(g_stateFile, L"wb");
  if (!f)
    return;
  fwrite(s, sizeof(*s), 1, f);
  fflush(f);
  fclose(f);
}
// Increment under a named mutex so concurrent clients serialize correctly.
static long bump(long PocState::*field, long delta) {
  HANDLE mtx = CreateMutexW(NULL, FALSE, L"WeaselRpcPocStateMutex");
  WaitForSingleObject(mtx, INFINITE);
  PocState s;
  state_load(&s);
  s.*field += delta;
  long result = s.*field;
  state_save(&s);
  ReleaseMutex(mtx);
  CloseHandle(mtx);
  return result;
}

// ---- requestId dedup cache (demonstrates exactly-once is WEasel's job) ----
// Small fixed cache keyed on requestId per session, guarded by a mutex.
struct DedupSlot {
  unsigned long requestId;
  long applied;  // 1 = this request already executed
};
static CRITICAL_SECTION g_dedupCs;
static DedupSlot g_dedup[256];
static bool g_dedupInit = false;
static bool dedup_already_applied(unsigned long rid) {
  if (rid == 0)
    return false;  // 0 = no dedup requested
  if (!g_dedupInit)
    return false;
  EnterCriticalSection(&g_dedupCs);
  bool found = false;
  for (int i = 0; i < 256; ++i) {
    if (g_dedup[i].applied && g_dedup[i].requestId == rid) {
      found = true;
      break;
    }
  }
  if (!found) {
    // reserve a free slot
    for (int i = 0; i < 256; ++i) {
      if (!g_dedup[i].applied) {
        g_dedup[i].requestId = rid;
        g_dedup[i].applied = 1;
        break;
      }
    }
  }
  LeaveCriticalSection(&g_dedupCs);
  return found;
}

// ---- self SID capture + identity name lookup ------------------------------
static void capture_self_sid() {
  HANDLE tok = NULL;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
    return;
  DWORD needed = 0;
  GetTokenInformation(tok, TokenUser, NULL, 0, &needed);
  if (needed == 0) {
    CloseHandle(tok);
    return;
  }
  PTOKEN_USER tu = (PTOKEN_USER)malloc(needed);
  if (tu && GetTokenInformation(tok, TokenUser, tu, needed, &needed)) {
    DWORD len = GetLengthSid(tu->User.Sid);
    g_selfSid = (PSID)malloc(len);
    if (g_selfSid)
      CopySid(len, g_selfSid, tu->User.Sid);
  }
  free(tu);
  CloseHandle(tok);
  g_selfPid = GetCurrentProcessId();
}

static void user_name_from_sid(PSID sid, wchar_t* out, size_t cch) {
  wcscpy_s(out, cch, L"?");
  if (!sid)
    return;
  wchar_t dom[128] = L"";
  DWORD domLen = 128;
  SID_NAME_USE use;
  wchar_t name[128] = L"";
  DWORD nameLen = 128;
  if (LookupAccountSidW(NULL, sid, name, &nameLen, dom, &domLen, &use)) {
    if (dom[0]) {
      wcscpy_s(out, cch, dom);
      wcscat_s(out, cch, L"\\");
      wcscat_s(out, cch, name);
    } else {
      wcscpy_s(out, cch, name);
    }
  }
}

// ---- RPC runtime memory hooks --------------------------------------------
// Fixed-size out structs mean no server alloc is on the hot path, but the
// runtime can still call these for [string]/conformant cases; supply them.
void* __RPC_USER midl_user_allocate(size_t bytes) {
  return HeapAlloc(GetProcessHeap(), 0, bytes);
}
void __RPC_USER midl_user_free(void* p) {
  if (p)
    HeapFree(GetProcessHeap(), 0, p);
}
// NOTE: MIDL_user_allocate/free are macros aliasing midl_user_* in rpcdce.h;
// defining them again here would be a duplicate definition (C2084).

// ---- security callback ----------------------------------------------------
// Runs on a NEW client / new interface use, NOT for every call. Must therefore
// NOT be the only place business checks live (those are per-manager). We enforce
// identity: caller user SID must equal the server's own user SID.
// Declared RPC_ENTRY per RPC_IF_CALLBACK_FN ("must be declared as RPC_ENTRY").
RPC_STATUS RPC_ENTRY
poc_security_callback(RPC_IF_HANDLE /*if_spec*/, void* arg /*client binding*/) {
  RPC_BINDING_HANDLE binding = (RPC_BINDING_HANDLE)arg;
  if (!binding)
    return RPC_S_OK;

  // Do not trust null session; reject it explicitly (MS Null Sessions).
  RPC_STATUS st = RpcImpersonateClient(binding);
  if (st != RPC_S_OK) {
    // Cannot even get the client token -> reject.
    return RPC_S_ACCESS_DENIED;
  }

  BOOL allowed = FALSE;
  HANDLE tok = NULL;
  // OpenAsSelf=FALSE -> open the thread's IMPERSONATION token (the client we
  // just impersonated). With TRUE we would read the server's own token and the
  // check would be meaningless.
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, FALSE, &tok)) {
    DWORD needed = 0;
    GetTokenInformation(tok, TokenUser, NULL, 0, &needed);
    if (needed) {
      PTOKEN_USER tu = (PTOKEN_USER)malloc(needed);
      if (tu && GetTokenInformation(tok, TokenUser, tu, needed, &needed) &&
          g_selfSid) {
        allowed = EqualSid(tu->User.Sid, g_selfSid) ? TRUE : FALSE;
      }
      free(tu);
    }
    CloseHandle(tok);
  }
  RpcRevertToSelf();
  return allowed ? RPC_S_OK : RPC_S_ACCESS_DENIED;
}

// ---- managers -------------------------------------------------------------
// Generated prototypes live in WeaselRpcPoc.h; the [async] BlockingOp has the
// async signature. Bodies implement a synthetic librime-like session model.

long __RPC_USER
Ping(handle_t hBinding, RpcSessionId sessionId) {
  require_self_or_raise();
  // Mirror OnEcho/FindSession: return nonzero for a known session. Here any
  // nonzero session id is "known" (synthetic model).
  return sessionId != 0 ? (long)sessionId : 0;
}

// Manager required by the V2 server stub (WeaselRpcPocV2_s.c) so linking the
// v2 ifspec resolves. Only reachable if a v2 client somehow got past the version
// gate; kept trivial for R9 (a v1 client is rejected before this runs).
long __RPC_USER PingV2(handle_t hBinding, unsigned long sessionId) {
  require_self_or_raise();
  return sessionId != 0 ? (long)sessionId : 0;
}

void __RPC_USER GetProtocolInfo(handle_t hBinding,
                                long* protocolVersion,
                                RpcStatusReply* status) {
  require_self_or_raise();
  *protocolVersion = POC_PROTOCOL_VERSION;
  memset(status, 0, sizeof(*status));
  wcscpy_s(status->schemaName, POC_MAX_SCHEMA_CHARS, L"luna_pinyin");
  wcscpy_s(status->schemaId, POC_MAX_SCHEMA_CHARS, L"luna_pinyin");
}

void __RPC_USER QueryServerIdentity(handle_t hBinding,
                                    RpcServerIdentity* identity) {
  require_self_or_raise();
  memset(identity, 0, sizeof(*identity));
  identity->protocolVersion = POC_PROTOCOL_VERSION;
  identity->pid = g_selfPid;
  // Report the ACCOUNT this server runs under -- deliberately NOT a claim of
  // executable identity (another process of the same user matches too).
  if (g_selfSid) {
    user_name_from_sid(g_selfSid, identity->userName,
                       sizeof(identity->userName) / sizeof(wchar_t));
  }
}

void __RPC_USER StartSession(handle_t hBinding,
                             RpcClientInfo clientInfo,
                             unsigned long requestId,
                             RpcSessionId* sessionId,
                             long* errorCode) {
  require_self_or_raise();
  // Reject an obviously invalid client (empty app) to exercise business errors.
  if (clientInfo.clientApp[0] == L'\0') {
    *sessionId = 0;
    *errorCode = POC_E_BADARG;
    return;
  }
  bool dup = dedup_already_applied(requestId);
  // Create the session exactly once per requestId. If this requestId was
  // already applied, we do NOT allocate a second session -- demonstrating the
  // dedup cache Weasel would own. (The RPC runtime itself never does this.)
  long n = 0;
  if (!dup)
    n = bump(&PocState::sessionCount, 1);
  else
    n = -1;  // sentinel: caller can observe dedup hit
  // Assign a synthetic id = current session count (never 0).
  PocState s;
  state_load(&s);
  *sessionId = (RpcSessionId)(s.sessionCount > 0 ? s.sessionCount : 1);
  *errorCode = POC_OK;
}

void __RPC_USER ProcessKeyEvent(handle_t hBinding,
                                KeyEventPacked keyEvent,
                                RpcSessionId sessionId,
                                unsigned long requestId,
                                RpcKeyReply* reply) {
  require_self_or_raise();
  memset(reply, 0, sizeof(*reply));
  if (sessionId == 0) {
    reply->errorCode = POC_E_NOSUCHSESSION;
    reply->eaten = 0;
    return;
  }
  unsigned short keycode = (unsigned short)(keyEvent & 0xffff);
  // Synthetic: lowercase letters are "eaten" and produce a comm line, like the
  // production test handler returning TRUE with a greeting line.
  if (keycode >= L'a' && keycode <= L'z') {
    reply->eaten = 1;
    reply->commLineCount = 1;
    wcscpy_s(reply->commLines[0], POC_MAX_LINE_CHARS, L"Greeting=Hello, PoC.\n");
    reply->context.currentPage = 0;
    reply->context.totalPages = 1;
    reply->context.candyCount = 0;
  } else {
    reply->eaten = 0;
  }
  reply->status.asciiMode = 0;
  reply->status.composing = reply->eaten;
  reply->errorCode = POC_OK;
}

void __RPC_USER CommitComposition(handle_t hBinding,
                                  RpcSessionId sessionId,
                                  unsigned long requestId,
                                  long* committed,
                                  long* errorCode) {
  require_self_or_raise();
  if (sessionId == 0) {
    *committed = 0;
    *errorCode = POC_E_NOSUCHSESSION;
    return;
  }
  bool dup = dedup_already_applied(requestId);
  if (dup) {
    // Already applied this requestId: report committed but do NOT re-apply.
    *committed = 1;
    *errorCode = POC_OK;
    return;
  }
  bump(&PocState::commitCount, 1);  // real side effect
  if (g_commitKillFirst) {
    // Side effect already persisted to the state file. Now die BEFORE the
    // reply leaves the pipe -> client cannot see the result. This is the
    // "executed but response lost" ambiguity (R18c).
    fflush(NULL);
    ExitProcess(0);
  }
  *committed = 1;
  *errorCode = POC_OK;
}

long __RPC_USER SessionCount(handle_t hBinding) {
  require_self_or_raise();
  PocState s;
  state_load(&s);
  return s.sessionCount;
}
long __RPC_USER CommitCount(handle_t hBinding, RpcSessionId sessionId) {
  require_self_or_raise();
  PocState s;
  state_load(&s);
  return s.commitCount;
}

// R6/R7: reaching the manager already proves [range] accepted the length. The
// conformant array was allocated via midl_user_allocate and is freed by the
// runtime after the call; the manager must not free it.
void __RPC_USER PayloadProbe(handle_t hBinding,
                             long len,
                             wchar_t data[]) {
  require_self_or_raise();
  (void)len;
  (void)data;
}

// True asynchronous manager (ACF [async]): the runtime passes an RPC_ASYNC_STATE*
// first. The manager decides when to complete or abort, and can observe client
// cancellation with RpcServerTestCancel(RpcAsyncGetCallHandle(pAsync)).
void __RPC_USER BlockingOp(RPC_ASYNC_STATE* pAsync,
                           handle_t hBinding,
                           long mode,
                           unsigned long waitMs,
                           long* serverFinished) {
  if (!client_is_self()) {
    RpcAsyncAbortCall(pAsync, (unsigned long)RPC_S_ACCESS_DENIED);
    return;
  }
  *serverFinished = 0;
  switch (mode) {
    case POC_BLOCK_IMMEDIATE:
      *serverFinished = 1;
      RpcAsyncCompleteCall(pAsync, NULL);
      return;
    case POC_BLOCK_HANG_IGNORE_CANCEL:
      // Ignores cancellation and runs to completion: "cancel is a request".
      Sleep(waitMs);
      *serverFinished = 1;
      RpcAsyncCompleteCall(pAsync, NULL);
      return;
    case POC_BLOCK_POLL_TESTCANCEL_ABORT: {
      // Cooperative: poll RpcServerTestCancel; abort as soon as the client
      // cancels, without completing the operation.
      ULONGLONG until = GetTickCount64() + waitMs;
      while (GetTickCount64() < until) {
        RPC_STATUS st = RpcServerTestCancel(RpcAsyncGetCallHandle(pAsync));
        if (st == RPC_S_OK) {
          // RPC_S_CALL_CANCELLED propagates to the client as the call's status.
          RpcAsyncAbortCall(pAsync, (unsigned long)RPC_S_CALL_CANCELLED);
          return;
        }
        Sleep(20);
      }
      *serverFinished = 1;
      RpcAsyncCompleteCall(pAsync, NULL);
      return;
    }
    case POC_BLOCK_HANG_COMPLETE_AFTER_CANCEL:
      // Client cancels, server finishes anyway and completes the call: models
      // an effect that still happened despite cancellation.
      Sleep(waitMs);
      *serverFinished = 1;
      RpcAsyncCompleteCall(pAsync, NULL);
      return;
    default:
      RpcAsyncCompleteCall(pAsync, NULL);
      return;
  }
}

// ---- registration & listen ------------------------------------------------
static void usage(const wchar_t* /*argv0*/) {
  wprintf(L"server_poc [--endpoint NAME] [--v2-server] [--state FILE] "
          L"[--commit-kill-first] [--print-status]\n");
}

static void write_ready(const wchar_t* path, const wchar_t* tag,
                        unsigned long code) {
  if (!path)
    return;
  FILE* f = _wfopen(path, L"wb");
  if (!f)
    return;
  // Narrow stream + %ls so the marker is plain ASCII. A wide-oriented
  // fwprintf wrote UTF-16 (NUL bytes); the harness's fread/strstr then saw
  // only the first character ("R" instead of "READY").
  fprintf(f, "%ls code=%lu\n", tag, code);
  fclose(f);
}

int __cdecl wmain(int argc, wchar_t** argv) {
  capture_self_sid();
  InitializeCriticalSection(&g_dedupCs);
  g_dedupInit = true;

  const wchar_t* endpoint = POC_ENDPOINT;
  const wchar_t* readyFile = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (!wcscmp(argv[i], L"--endpoint") && i + 1 < argc)
      endpoint = argv[++i];
    else if (!wcscmp(argv[i], L"--state") && i + 1 < argc)
      g_stateFile = argv[++i];
    else if (!wcscmp(argv[i], L"--ready-file") && i + 1 < argc)
      readyFile = argv[++i];
    else if (!wcscmp(argv[i], L"--v2-server"))
      g_v2Server = TRUE;
    else if (!wcscmp(argv[i], L"--commit-kill-first"))
      g_commitKillFirst = TRUE;
    else if (!wcscmp(argv[i], L"--print-status"))
      g_printStatus = TRUE;
  }

  RPC_STATUS st = RpcServerUseProtseqEpW(
      (RPC_WSTR)POC_PROTSEQ, RPC_C_PROTSEQ_MAX_REQS_DEFAULT, (RPC_WSTR)endpoint,
      NULL);
  if (st != RPC_S_OK) {
    // RPC_S_DUPLICATE_ENDPOINT means someone else holds it (R13 / R14).
    write_ready(readyFile, L"DUP", (unsigned long)st);
    if (g_printStatus)
      wprintf(L"STATUS=DUP_ENDPOINT code=%lu\n", (unsigned long)st);
    return (int)st;
  }

  if (g_v2Server) {
    st = RpcServerRegisterIf2(WeaselRpcPocV2_v2_0_s_ifspec, NULL, NULL,
                              RPC_IF_ALLOW_SECURE_ONLY | RPC_IF_AUTOLISTEN,
                              RPC_C_LISTEN_MAX_CALLS_DEFAULT,
                              (unsigned)-1, poc_security_callback);
  } else {
    st = RpcServerRegisterIfEx(WeaselRpcPoc_v1_0_s_ifspec, NULL, NULL,
                               RPC_IF_ALLOW_SECURE_ONLY | RPC_IF_AUTOLISTEN,
                               RPC_C_LISTEN_MAX_CALLS_DEFAULT,
                               poc_security_callback);
  }
  if (st != RPC_S_OK) {
    write_ready(readyFile, L"REGISTER_FAIL", (unsigned long)st);
    if (g_printStatus)
      wprintf(L"STATUS=REGISTER_FAIL code=%lu\n", (unsigned long)st);
    return (int)st;
  }

  // RPC_IF_AUTOLISTEN: the runtime listens from registration onward; an explicit
  // RpcServerListen does not affect auto-listen interfaces, so we do not call it.
  write_ready(readyFile, L"READY", 0);
  if (g_printStatus)
    wprintf(L"STATUS=READY\n");

  // Park until killed by the harness.
  for (;;)
    Sleep(60000);

  // (unreachable in the kill model, kept for completeness)
  RpcMgmtStopServerListening(NULL);
  RpcServerUnregisterIf(NULL, NULL, FALSE);
  return 0;
}
