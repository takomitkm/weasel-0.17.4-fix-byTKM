// client_poc.cpp -- a minimal ncalrpc client used by the integration tests and
// for manual runs. Independent process from the server. Only ncalrpc: the
// string binding is fixed to "ncalrpc:[endpoint]"; there is no network/pipe RPC
// fallback anywhere.
#include <windows.h>
#include <rpc.h>
#include <rpcdce.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

#include "WeaselRpcPoc.h"
#include "client_lib.h"
#include "poc_common.h"

static const wchar_t* g_endpoint = POC_ENDPOINT;

static void usage() {
  wprintf(L"client_poc <op> [args] [--endpoint NAME] [--principal SPN]\n"
          L"ops: ping <sid> | info | id | start <reqid> | key <code> <sid> "
          L"<reqid> | commit <sid> <reqid> | sessions | commits <sid> |"
          L" payload <len> | block <mode> <waitMs> <timeoutMs> <abortive0/1>\n");
}

// Allocators for MIDL [out] heap params (rpcdce.h aliases MIDL_user_* to these
// lowercase names; do NOT define the uppercase form as well -- C2084).
void* __RPC_USER midl_user_allocate(size_t bytes) {
  return malloc(bytes);
}
void __RPC_USER midl_user_free(void* p) {
  free(p);
}

// Run an RPC op body under SEH so a runtime rejection (cross-user ACCESS_DENIED,
// version mismatch) becomes a clean, parseable exit instead of an unhandled-
// exception crash. Returns 0 on success, 3 if an RPC exception was raised.
static int guarded(void (*fn)(PocClient*), PocClient* c) {
  int rc = 0;
  __try {
    fn(c);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    wprintf(L"RPC_EXCEPTION code=0x%08lx\n", (unsigned long)GetExceptionCode());
    wprintf(L"DENIED\n");  // distinct token the cross-user test greps for
    rc = 3;
  }
  return rc;
}

// ---- op bodies (each runs inside the SEH guard) ---------------------------
static long g_arg_code = 0, g_arg_sid = 0, g_arg_req = 0;  // scratch args
static void op_id(PocClient* c) {
  RpcServerIdentity id;
  memset(&id, 0, sizeof(id));
  QueryServerIdentity(c->binding, &id);
  wprintf(L"ID user=%s pid=%lu proto=%ld\n", id.userName, (unsigned long)id.pid,
          id.protocolVersion);
}
static void op_ping(PocClient* c) {
  wprintf(L"PING=%ld\n", Ping(c->binding, (RpcSessionId)g_arg_sid));
}
static void op_info(PocClient* c) {
  long pv = 0;
  RpcStatusReply st2;
  memset(&st2, 0, sizeof(st2));
  GetProtocolInfo(c->binding, &pv, &st2);
  wprintf(L"PROTO=%ld schema=%s\n", pv, st2.schemaName);
}
static void op_start(PocClient* c) {
  RpcClientInfo ci;
  memset(&ci, 0, sizeof(ci));
  wcscpy_s(ci.clientApp, L"client_poc.exe");
  wcscpy_s(ci.clientType, L"tsf");
  RpcSessionId sid = 0;
  long err = 0;
  StartSession(c->binding, ci, (unsigned long)g_arg_req, &sid, &err);
  wprintf(L"SESSION=%lu err=%ld\n", (unsigned long)sid, err);
}
static void op_key(PocClient* c) {
  KeyEventPacked ke = (unsigned long)(g_arg_code & 0xffff);
  RpcKeyReply reply;
  memset(&reply, 0, sizeof(reply));
  ProcessKeyEvent(c->binding, ke, (RpcSessionId)g_arg_sid,
                  (unsigned long)g_arg_req, &reply);
  wprintf(L"EATEN=%ld err=%ld comm0=%s\n", reply.eaten, reply.errorCode,
          reply.commLines[0]);
}
static void op_commit(PocClient* c) {
  long committed = 0, err = 0;
  // g_arg_sid = session id, g_arg_req = request id
  CommitComposition(c->binding, (RpcSessionId)g_arg_sid,
                    (unsigned long)g_arg_req, &committed, &err);
  wprintf(L"COMMITTED=%ld err=%ld\n", committed, err);
}
static void op_sessions(PocClient* c) {
  wprintf(L"SESSIONS=%ld\n", SessionCount(c->binding));
}
static void op_commits(PocClient* c) {
  wprintf(L"COMMITS=%ld\n", CommitCount(c->binding, (RpcSessionId)g_arg_sid));
}
static void op_payload(PocClient* c) {
  // g_arg_code = declared length; sends that many chars (legal up to 4096).
  long n = (long)g_arg_code;
  std::vector<wchar_t> buf((size_t)n + 1, L'x');
  PayloadProbe(c->binding, n, buf.data());
  wprintf(L"PAYLOAD_OK len=%ld\n", n);
}

int wmain(int argc, wchar_t** argv) {
  const wchar_t* principal = nullptr;
  const wchar_t* outPath = nullptr;
  std::vector<wchar_t*> pos;
  for (int i = 1; i < argc; ++i) {
    if (!wcscmp(argv[i], L"--endpoint") && i + 1 < argc)
      g_endpoint = argv[++i];
    else if (!wcscmp(argv[i], L"--principal") && i + 1 < argc)
      principal = argv[++i];
    else if (!wcscmp(argv[i], L"--out") && i + 1 < argc)
      outPath = argv[++i];
    else
      pos.push_back(argv[i]);
  }
  if (outPath) {
    FILE* f = nullptr;
    if (_wfreopen_s(&f, outPath, L"w", stdout) == 0 && f)
      setvbuf(stdout, nullptr, _IONBF, 0);
  }
  if (pos.empty()) {
    usage();
    return 100;
  }

  auto arg = [&](int k) -> unsigned long {
    return (k < (int)pos.size()) ? wcstoul(pos[k], NULL, 0) : 0;
  };
  const wchar_t* op = pos[0];

  PocClient c;
  RPC_STATUS st = PocClientOpen(&c, g_endpoint, principal);
  if (st != RPC_S_OK) {
    wprintf(L"CONNECT_FAIL code=%lu\n", (unsigned long)st);
    return 2;  // R10: server not up -> connect fails
  }

  int rc = 0;
  if (!wcscmp(op, L"block")) {
    long finished = 0;
    int r = PocClientBlockingOpTimeout(
        &c, (long)arg(1), arg(2), arg(3), arg(4) != 0, &finished);
    wprintf(L"BLOCK result=%d finished=%ld\n", r, finished);
    rc = (r == 0 || r == 1 || r == 2) ? 0 : 3;
  } else if (!wcscmp(op, L"id")) {
    rc = guarded(op_id, &c);
  } else if (!wcscmp(op, L"ping")) {
    g_arg_sid = arg(1);
    rc = guarded(op_ping, &c);
  } else if (!wcscmp(op, L"info")) {
    rc = guarded(op_info, &c);
  } else if (!wcscmp(op, L"start")) {
    g_arg_req = arg(1);
    rc = guarded(op_start, &c);
  } else if (!wcscmp(op, L"key")) {
    g_arg_code = arg(1);
    g_arg_sid = arg(2);
    g_arg_req = arg(3);
    rc = guarded(op_key, &c);
  } else if (!wcscmp(op, L"commit")) {
    g_arg_sid = arg(1);   // session
    g_arg_req = arg(2);   // requestId
    rc = guarded(op_commit, &c);
  } else if (!wcscmp(op, L"sessions")) {
    rc = guarded(op_sessions, &c);
  } else if (!wcscmp(op, L"commits")) {
    g_arg_sid = arg(1);
    rc = guarded(op_commits, &c);
  } else if (!wcscmp(op, L"payload")) {
    g_arg_code = arg(1);
    rc = guarded(op_payload, &c);
  } else {
    usage();
    rc = 100;
  }

  PocClientClose(&c);
  return rc;
}
