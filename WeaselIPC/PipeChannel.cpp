#include "stdafx.h"

#include <PipeChannel.h>

using namespace weasel;
using namespace std;
using namespace boost;

#define _ThrowLastError throw ::GetLastError()
#define _ThrowCode(__c) throw __c
#define _ThrowIfNot(__c)                 \
  {                                      \
    DWORD err;                           \
    if ((err = ::GetLastError()) != __c) \
      throw err;                         \
  }

PipeChannelBase::PipeChannelBase(std::wstring&& pn_cmd,
                                 size_t bs = 4 * 1024,
                                 SECURITY_ATTRIBUTES* s = NULL)
    : pname(pn_cmd), buff_size(bs), sa(s) {};

PipeChannelBase::~PipeChannelBase() {
  // Thread-specific pointers are cleaned up automatically
}

bool PipeChannelBase::_Ensure() {
  try {
    HANDLE* phandle = _GetPipeHandle();
    if (_Invalid(*phandle)) {
      *phandle = _Connect(pname.c_str());
      return !_Invalid(*phandle);
    }
  } catch (...) {
    // A failed connect must not disappear silently: the caller falls back to
    // "don't eat the key", which otherwise looks like a plain missed keystroke.
    ReportIpcFault(IpcFaultCategory::PipeError, "PipeChannel::_Ensure",
                   "connect failed");
    return false;
  }

  return true;
}

HANDLE PipeChannelBase::_Connect(const wchar_t* name) {
  HANDLE pipe = INVALID_HANDLE_VALUE;
  // Bound the wait. _Connect() runs on the host's UI thread (TSF callbacks), so
  // an unbounded retry loop -- e.g. the server keeps the name but every pipe
  // instance stays busy after a wedged connection thread -- freezes typing with
  // no way out until the user switches IME. Give up after ~2s and let the
  // caller fall back to "don't eat the key".
  const ULONGLONG deadline = ::GetTickCount64() + 2000;
  while (_Invalid(pipe = _TryConnect())) {
    if (::GetTickCount64() >= deadline)
      return INVALID_HANDLE_VALUE;
    ::WaitNamedPipe(name, 200);
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  if (!SetNamedPipeHandleState(pipe, &mode, NULL, NULL)) {
    _ThrowLastError;
  }
  return pipe;
}

void PipeChannelBase::_Reconnect() {
  HANDLE* phandle = _GetPipeHandle();
  _FinalizePipe(*phandle);
  _Ensure();
}

HANDLE PipeChannelBase::_TryConnect() {
  auto pipe = ::CreateFile(pname.c_str(), GENERIC_READ | GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, 0, NULL);
  if (!_Invalid(pipe)) {
    // connected to the pipe
    return pipe;
  }
  // being busy is not really an error since we just need to wait.
  _ThrowIfNot(ERROR_PIPE_BUSY);
  // All pipe instances are busy
  return INVALID_HANDLE_VALUE;
}

size_t PipeChannelBase::_WritePipe(HANDLE pipe, size_t s, char* b) {
  DWORD lwritten = 0;
  if (!::WriteFile(pipe, b, (DWORD)s, &lwritten, NULL)) {
    _ThrowLastError;
  }
  if (lwritten != s) {
    // A short write is not a complete logical message. Do not paper over it
    // with a successful return (Mozc and MSIME both reject short frames).
    ::SetLastError(ERROR_WRITE_FAULT);
    _ThrowLastError;
  }
  ::FlushFileBuffers(pipe);
  return lwritten;
}

void PipeChannelBase::_FinalizePipe(HANDLE& p) {
  if (!_Invalid(p)) {
    DisconnectNamedPipe(p);
    CloseHandle(p);
  }
  p = INVALID_HANDLE_VALUE;
}

void PipeChannelBase::_Receive(HANDLE pipe, LPVOID msg, size_t rec_len) {
  DWORD lread = 0;
  auto ctx = _GetContext();
  // The body buffer is reused across messages on this thread. Clear it before
  // every receive so a short/header-only response can never expose bytes from
  // an earlier, longer response.
  memset(ctx->buffer.get(), 0, buff_size);
  ctx->received_bytes = 0;

  BOOL success = ::ReadFile(pipe, msg, (DWORD)rec_len, &lread, NULL);
  if (!success) {
    _ThrowIfNot(ERROR_MORE_DATA);

    // The first read consumed part of the logical message into msg (which may
    // be only the 4-byte result). Read the remainder into the body buffer.
    success = ::ReadFile(pipe, ctx->buffer.get(), (DWORD)(buff_size - rec_len),
                         &lread, NULL);
    if (!success) {
      // A message larger than the channel buffer is a framing failure, not a
      // partial response to hand to the parser.
      ReportIpcFault(IpcFaultCategory::ProtocolError, "PipeChannel::_Receive",
                     "response body exceeded the pipe buffer");
      _ThrowLastError;
    }
    ctx->received_bytes = lread;
  } else if (lread != rec_len) {
    // A successful read that did not fill the header cannot yield a valid
    // DWORD result; do not interpret uninitialized/partial bytes.
    ReportIpcFault(IpcFaultCategory::ProtocolError, "PipeChannel::_Receive",
                   "partial response header");
    ::SetLastError(ERROR_INVALID_DATA);
    _ThrowLastError;
  }
  ctx->has_body = false;
}

HANDLE PipeChannelBase::_ConnectServerPipe(std::wstring& pn) {
  HANDLE pipe =
      CreateNamedPipe(pn.c_str(), PIPE_ACCESS_DUPLEX,
                      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                      PIPE_UNLIMITED_INSTANCES, buff_size, buff_size, 0, sa);
  if (pipe == INVALID_HANDLE_VALUE || !::ConnectNamedPipe(pipe, NULL)) {
    _ThrowLastError;
  }
  return pipe;
}
