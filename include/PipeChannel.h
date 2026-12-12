#pragma once
#include <string>
#include <memory>
#include <windows.h>
#include <exception>
#include <IpcFaultReporter.h>
#include <boost/interprocess/streams/bufferstream.hpp>
#include <boost/thread.hpp>
#include <boost/thread/tss.hpp>

namespace weasel {

class PipeChannelBase {
 public:
  using Stream = boost::interprocess::wbufferstream;

  struct ChannelContext {
    std::unique_ptr<char[]> buffer;
    std::unique_ptr<Stream> write_stream;
    bool has_body;
    // Bytes of the current response body actually read from the pipe.
    size_t received_bytes;

    ChannelContext(size_t bs)
        : buffer(std::make_unique<char[]>(bs)),
          has_body(false),
          received_bytes(0) {}
  };

  PipeChannelBase(std::wstring&& pn_cmd, size_t bs, SECURITY_ATTRIBUTES* s);
  ~PipeChannelBase();

 protected:
  /* To ensure connection before operation */
  bool _Ensure();
  /* Connect pipe as client */
  HANDLE _Connect(const wchar_t* name);
  /* To reconnect message pipe */
  void _Reconnect();
  /* Try to connect for one time */
  HANDLE _TryConnect();
  size_t _WritePipe(HANDLE p, size_t s, char* b);
  void _FinalizePipe(HANDLE& p);
  void _Receive(HANDLE pipe, LPVOID msg, size_t rec_len);
  // A receive that failed part-way left the stream desynchronized (bytes of a
  // rejected message remain, or the peer broke the pipe). Drop the cached
  // client handle for this thread so the next operation reconnects instead of
  // reading leftover bytes as a fresh response. Server threads pass their own
  // per-connection handle and finalize it themselves; this no-ops for them.
  void _InvalidateAfterReceiveFailure(HANDLE pipe);
  /* Try to get a connection from client */
  HANDLE _ConnectServerPipe(std::wstring& pn);
  inline bool _Invalid(HANDLE p) const { return p == INVALID_HANDLE_VALUE; }

  HANDLE* _GetPipeHandle() const {
    if (!hpipe_ptr.get()) {
      hpipe_ptr.reset(new HANDLE(INVALID_HANDLE_VALUE));
    }
    return hpipe_ptr.get();
  }

  ChannelContext* _GetContext() const {
    if (!context.get()) {
      context.reset(new ChannelContext(buff_size));
    }
    return context.get();
  }

 protected:
  std::wstring pname;
  // Thread-local pipe handle for isolation
  mutable boost::thread_specific_ptr<HANDLE> hpipe_ptr;
  const size_t buff_size;
  // Thread-local context for buffer and state
  mutable boost::thread_specific_ptr<ChannelContext> context;

 private:
  /* Security attributes */
  SECURITY_ATTRIBUTES* sa;
};

/* Pipe based IPC channel */
template <typename _TyMsg,
          typename _TyRes = DWORD,
          size_t _MsgSize = sizeof(_TyMsg),
          size_t _ResSize = sizeof(_TyRes)>
class PipeChannel : public PipeChannelBase {
 public:
  /* Type definitions */

  using Ptr = std::shared_ptr<PipeChannel>;
  using UPtr = std::unique_ptr<PipeChannel>;
  using Msg = _TyMsg;
  using Res = _TyRes;

  enum class ChannalCommand { NEW_MSG_PIPE, REFRESH };

 public:
  PipeChannel(std::wstring&& pn_cmd,
              SECURITY_ATTRIBUTES* s = NULL,
              size_t bs = 64 * 1024)
      : PipeChannelBase(std::move(pn_cmd), bs, s) {}

 public:
  /* Common pipe operations */

  bool Connect() { return _Ensure(); }
  bool Connected() const {
    HANDLE* phandle = _GetPipeHandle();
    return !_Invalid(*phandle);
  }
  void Disconnect() {
    HANDLE* phandle = _GetPipeHandle();
    _FinalizePipe(*phandle);
  }

  /* Write data to buffer */

  template <typename _TyWrite>
  void Write(_TyWrite cnt) {
    _GetContext()->has_body = true;
    _BufferWriteStream() << cnt;
  }

  /* Write data to buffer */
  template <typename _TyWrite>
  PipeChannel& operator<<(_TyWrite cnt) {
    Write(cnt);
    return *this;
  }

  _TyRes Transact(Msg& msg) {
    _Ensure();
    HANDLE* phandle = _GetPipeHandle();
    _Send(*phandle, msg);
    return _ReceiveResponse();
  }

  void ClearBufferStream() {
    auto ctx = _GetContext();
    ctx->has_body = false;
    if (ctx->write_stream != nullptr) {
      ctx->write_stream.reset(nullptr);
    }
  }

  void SetReceiveSizeForTest(size_t n) { _GetContext()->received_bytes = n; }

  char* SendBuffer() const { return _GetContext()->buffer.get() + _MsgSize; }

  char* ReceiveBuffer() const { return _GetContext()->buffer.get() + _ResSize; }
  size_t ReceiveBufferSize() const { return buff_size - _ResSize; }

  template <typename _TyHandler>
  bool HandleResponseData(_TyHandler const& handler) {
    if (!handler) {
      return false;
    }

    // The handler (ResponseParser) parses IPC payloads and may throw, e.g. on a
    // version/ABI mismatch between WeaselServer.exe and weasel.dll. Never let
    // that escape the caller (the host UI thread) -> 0xc000041d.
    // The handler must see only bytes belonging to the current message. The
    // response DWORD lives in the channel buffer prefix; received_bytes is
    // the number of body bytes read after it. Stale bytes from a previous
    // longer response are never exposed.
    try {
      const auto ctx = _GetContext();
      const size_t capped_bytes =
          ctx->received_bytes > buff_size ? buff_size : ctx->received_bytes;
      const UINT length_chars = (UINT)(capped_bytes / sizeof(wchar_t));
      return handler((LPWSTR)ctx->buffer.get(), length_chars);
    } catch (const std::bad_alloc&) {
      ReportIpcFault(IpcFaultCategory::ResourceExhaustion,
                     "PipeChannel::HandleResponseData", "std::bad_alloc");
      return false;
    } catch (const std::exception& e) {
      ReportIpcFault(IpcFaultCategory::HandlerException,
                     "PipeChannel::HandleResponseData", e.what());
      return false;
    } catch (...) {
      ReportIpcFault(IpcFaultCategory::UnexpectedException,
                     "PipeChannel::HandleResponseData",
                     "non-standard exception");
      return false;
    }
  }

 protected:
  void _Send(HANDLE pipe, Msg& msg) {
    auto ctx = _GetContext();
    char* pbuff = ctx->buffer.get();
    DWORD lwritten = 0;

    *reinterpret_cast<Msg*>(pbuff) = msg;
    size_t body_bytes = 0;
    if (ctx->has_body && ctx->write_stream) {
      std::streampos pos = ctx->write_stream->tellp();
      if (pos == std::streampos(-1)) {
        // Boost's fixed-size buffer stream enters fail() when an insertion
        // overflows. tellp() is then -1; treating that as zero used to send a
        // header-only message. Reject explicitly instead.
        ReportIpcFault(IpcFaultCategory::ProtocolError, "PipeChannel::_Send",
                       "response body exceeded the pipe buffer");
        ClearBufferStream();
        throw static_cast<DWORD>(ERROR_INSUFFICIENT_BUFFER);
      }
      body_bytes = static_cast<size_t>(pos) * sizeof(wchar_t);
    }
    size_t data_sz = ctx->has_body ? (_MsgSize + body_bytes) : _MsgSize;
    if (data_sz > buff_size) {
      ReportIpcFault(IpcFaultCategory::ProtocolError, "PipeChannel::_Send",
                     "message exceeded the pipe buffer");
      ClearBufferStream();
      throw static_cast<DWORD>(ERROR_INSUFFICIENT_BUFFER);
    }

    try {
      _WritePipe(pipe, data_sz, pbuff);
    } catch (...) {
      // The handle cached for this thread is now invalid; reconnect and retry
      // once on the fresh handle. NB: _GetPipeHandle() returns HANDLE*, so it
      // must be dereferenced -- passing the pointer itself hands WriteFile() an
      // invalid handle, so the retry could never succeed (the request was
      // silently dropped and the send-context left dirty).
      _Reconnect();
      try {
        _WritePipe(*_GetPipeHandle(), data_sz, pbuff);
      } catch (...) {
        // The first write failed and the reconnect did not help either.
        // Report the retry failure itself so a dropped IPC send is
        // distinguishable from the first failure; the reporter
        // rate-limits per category.
        ReportIpcFault(IpcFaultCategory::PipeError, "PipeChannel::_Send",
                       "write failed again after reconnect");
        // Keep the send-context clean even when the retry fails, otherwise the
        // stale body / has_body survives into the next message.
        ClearBufferStream();
        throw;
      }
    }
    ClearBufferStream();
  }

  _TyRes _ReceiveResponse() {
    HANDLE* phandle = _GetPipeHandle();
    _TyRes result;
    _Receive(*phandle, &result, sizeof(result));
    return result;
  }

  Stream& _BufferWriteStream() {
    auto ctx = _GetContext();
    if (ctx->write_stream == nullptr) {
      char* pbuff = (char*)ctx->buffer.get() + _MsgSize;
      memset(pbuff, 0, buff_size - _MsgSize);
      ctx->write_stream =
          std::make_unique<Stream>((wchar_t*)pbuff, _SendBufferSizeW());
    }
    return *ctx->write_stream;
  }

 private:
  inline size_t _SendBufferSizeW() const {
    return (buff_size - _MsgSize) * sizeof(char) / sizeof(wchar_t);
  }

  inline size_t _ReceiveBufferSizeW() const {
    return (buff_size - _ResSize) * sizeof(char) / sizeof(wchar_t);
  }
};
};  // namespace weasel
