#pragma once
#include <WeaselIPCData.h>
#include <windows.h>
#include <map>
#include <memory>
#include <string>

namespace weasel {
class Deserializer;

// How the server advertised its protocol version in the current response.
// Kept separate from the numeric field: an invalid version line and a missing
// one both leave that field at -1, but they mean different things
// diagnostically.
//   Missing    no version line before the first business line: a
//              pre-handshake server; the payload is parsed for compatibility.
//   Valid      a well-formed version value was read.
//   Invalid    the version line exists but the value is malformed; the
//              payload is refused.
//   Unsupported a well-formed version that differs from
//              WEASEL_IPC_PROTOCOL_VERSION; the payload is refused.
//   Duplicate  more than one protocol.version field was seen; the payload is
//              refused. A later value must never override an earlier one.
//   Truncated  the stream died before even one complete line arrived.
enum class ProtocolVersionState {
  Missing,
  Valid,
  Invalid,
  Unsupported,
  Duplicate,
  Truncated,
};

// 解析server回應文本
struct ResponseParser {
  std::map<std::wstring, std::shared_ptr<Deserializer> > deserializers;

  std::wstring* p_commit;
  Context* p_context;
  Status* p_status;
  Config* p_config;
  UIStyle* p_style;

  // Protocol version advertised by the server in this response, or -1 when
  // the line was absent or invalid. Populated while parsing; the check happens
  // in operator(). For the reason behind -1, see `protocol_version_state`.
  int server_protocol_version = -1;
  ProtocolVersionState protocol_version_state = ProtocolVersionState::Missing;

  ResponseParser(std::wstring* commit,
                 Context* context = 0,
                 Status* status = 0,
                 Config* config = 0,
                 UIStyle* style = 0);

  // 重載函數調用運算符, 以扮做ResponseHandler
  bool operator()(LPWSTR buffer, UINT length);

  // 處理一行回應文本
  // Returns false when the line could not be applied (e.g. a malformed
  // serialized payload). operator() treats that as a failure of the whole
  // response and stops dispatching the lines that follow.
  bool Feed(const std::wstring& line);

 private:
  // Classify one protocol.version value (strict decimal); sets Valid/Invalid
  // and the numeric field. Returns false when a duplicate field is seen.
  bool _ParseProtocolVersionValue(const std::wstring& value);
  // Mark a second version field as malformed, keeping the first observation
  // authoritative.
  void _MarkDuplicateProtocolVersion();
  // Decide whether the payload may be parsed given the advertised version.
  // Marks an unsupported mismatch; a malformed value is refused as well.
  bool _ProtocolAllowsPayload();
  // Report the handshake outcome. `parsed_ok` disambiguates an absent version
  // line: a clean response means a pre-handshake server, a failed one means the
  // header never arrived.
  void _ReportProtocolVersion(bool parsed_ok);
};

}  // namespace weasel
