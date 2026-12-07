#include "stdafx.h"
#include <atomic>
#include <cerrno>
#include <climits>
#include <StringAlgorithm.hpp>
#include <WeaselIPC.h>
#include "Deserializer.h"

using namespace weasel;

ResponseParser::ResponseParser(std::wstring* commit,
                               Context* context,
                               Status* status,
                               Config* config,
                               UIStyle* style)
    : p_commit(commit),
      p_context(context),
      p_status(status),
      p_config(config),
      p_style(style) {
  Deserializer::Initialize(this);
}

bool ResponseParser::operator()(LPWSTR buffer, UINT length) {
  wbufferstream bs(buffer, length);
  std::wstring line;

  // ---- Phase 1: header. Recognize and validate the protocol header BEFORE
  // any business payload is deserialized. Only stateless lines are consumed
  // here: blanks, comments, protocol.* keys. A version that cannot be
  // trusted (malformed) or is not supported (mismatch) refuses the payload:
  // nothing below the gate is ever dispatched, so no business value can be
  // deserialized from an incompatible dialect.
  while (bs.good()) {
    std::getline(bs, line);
    if (!bs.good()) {
      // Stream died before a complete line arrived; nothing was dispatched.
      if (protocol_version_state == ProtocolVersionState::Missing)
        protocol_version_state = ProtocolVersionState::Truncated;
      ReportIpcFault(IpcFaultCategory::ProtocolError, "ResponseParser",
                     "response truncated before the header",
                     server_protocol_version);
      _ReportProtocolVersion(false);
      return false;
    }
    if (line.empty() || line[0] == L'#')
      continue;
    if (line == L".")
      break;  // clean end of a header-less response: pre-handshake server

    const std::wstring::size_type sep_pos = line.find_first_of(L'=');
    const std::wstring root =
        (sep_pos == std::wstring::npos) ? line : line.substr(0, sep_pos);
    if (root == L"protocol.version") {
      // Need an equality sign with a value part; a bare "protocol.version"
      // is malformed rather than absent. The first field is classified as
      // usual; any further one fails the response before payload dispatch.
      if (sep_pos == std::wstring::npos ||
          !_ParseProtocolVersionValue(line.substr(sep_pos + 1))) {
        _ReportProtocolVersion(false);
        return false;
      }
      continue;
    }
    if (starts_with(line, L"protocol."))
      continue;  // unknown protocol.* key: ignore, a newer server may add more
    if (root == L"action") {
      // Activating deserializers is metadata, not business state, so the
      // action line stays part of the header phase and the version line may
      // still follow it.
      if (!Feed(line)) {
        _ReportProtocolVersion(false);
        return false;
      }
      continue;
    }

    // First business line reached: the header phase is over. Gate the
    // payload on the advertised version before dispatching this line.
    if (!_ProtocolAllowsPayload()) {
      _ReportProtocolVersion(false);
      return false;
    }

    // ---- Phase 2: payload, starting with the pending business line. ----
    bool payload_ok = true;
    bool truncated = false;
    for (;;) {
      // A line that failed to apply (e.g. a malformed boost archive) fails
      // the whole response. Do not dispatch the remaining lines: a handler
      // must never see business values that depend on a payload we could
      // not read. The failure itself is reported by the deserializer that
      // rejected the line.
      if (!Feed(line)) {
        payload_ok = false;
        break;
      }
      if (!bs.good()) {
        // Defensive: the stream died right after the last dispatched line.
        payload_ok = false;
        truncated = true;
        break;
      }
      std::getline(bs, line);
      if (!bs.good()) {
        // Truncated payload: the response never reached its "." terminator.
        // That is a failure, not a success (matches the pre-gating parser).
        payload_ok = false;
        truncated = true;
        break;
      }
      if (line == L".") {
        break;  // clean end of response
      }
    }
    _ReportProtocolVersion(payload_ok);
    if (truncated) {
      ReportIpcFault(IpcFaultCategory::ProtocolError, "ResponseParser",
                     "response truncated before '.'", server_protocol_version);
    }
    return payload_ok;
  }

  // No business line was seen. Either the response ended cleanly on "." (a
  // header-less empty response from a pre-handshake server) or the buffer
  // was empty. The gate still applies: a malformed version line must refuse
  // the response even when no payload follows it.
  bool parsed_ok = bs.good() && line == L".";
  if (!_ProtocolAllowsPayload())
    parsed_ok = false;
  _ReportProtocolVersion(parsed_ok);
  return parsed_ok;
}

void ResponseParser::_MarkDuplicateProtocolVersion() {
  // Keep the first observation authoritative: never overwrite it with a
  // later value. -1 does not claim a version was understood.
  protocol_version_state = ProtocolVersionState::Duplicate;
  server_protocol_version = -1;
}

bool ResponseParser::_ParseProtocolVersionValue(const std::wstring& value) {
  if (protocol_version_state != ProtocolVersionState::Missing) {
    _MarkDuplicateProtocolVersion();
    return false;
  }
  // Only a plain, non-negative decimal integer is a valid version. wcstol
  // alone would accept leading whitespace and a sign, letting "-1" collide
  // with the "absent" sentinel used by the diagnostics below.
  bool valid = !value.empty();
  for (wchar_t ch : value) {
    if (ch < L'0' || ch > L'9') {
      valid = false;
      break;
    }
  }
  long parsed = 0;
  if (valid) {
    errno = 0;
    wchar_t* end = nullptr;
    parsed = wcstol(value.c_str(), &end, 10);
    // ERANGE catches values beyond long; the INT_MAX cap also covers
    // platforms where long is wider than the int field.
    valid = errno != ERANGE && end != value.c_str() && *end == L'\0' &&
            parsed <= INT_MAX;
  }
  if (valid) {
    protocol_version_state = ProtocolVersionState::Valid;
    server_protocol_version = static_cast<int>(parsed);
  } else {
    protocol_version_state = ProtocolVersionState::Invalid;
    server_protocol_version = -1;
  }
  return true;
}

bool ResponseParser::_ProtocolAllowsPayload() {
  // A well-formed version that differs from ours means the peer speaks a
  // dialect this client cannot validate: refuse the payload instead of
  // deserializing bytes whose meaning we cannot vouch for. A missing header
  // means a pre-handshake server and stays allowed for compatibility.
  if (protocol_version_state == ProtocolVersionState::Valid &&
      server_protocol_version != WEASEL_IPC_PROTOCOL_VERSION) {
    protocol_version_state = ProtocolVersionState::Unsupported;
    return false;
  }
  if (protocol_version_state == ProtocolVersionState::Invalid ||
      protocol_version_state == ProtocolVersionState::Duplicate)
    return false;
  return true;
}

void ResponseParser::_ReportProtocolVersion(bool parsed_ok) {
  // Reporting goes through the shared fault reporter: categorized, counted,
  // rate-limited, non-throwing, and non-modal (never blocks the host UI
  // thread the way the MessageBoxA in issue #1949 did). This is what makes a
  // half-installed server/client pairing visible in DebugView instead of
  // surfacing later as an archive exception inside a TSF callback (#1883).
  //
  // DoEditSession builds a fresh ResponseParser for every response, so a
  // per-instance flag cannot dedupe: the reporter rate-limits per category
  // at process scope instead.
  if (protocol_version_state == ProtocolVersionState::Truncated) {
    // The stream died before even one complete line arrived: no header could
    // exist yet, so this is distinct from an old server.
    ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch, "ResponseParser",
                   "response truncated before protocol.version",
                   server_protocol_version);
  } else if (protocol_version_state == ProtocolVersionState::Missing) {
    // No version line. Either the peer predates the handshake, or the response
    // was cut before the header could be read -- say which one.
    if (parsed_ok) {
      ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch,
                     "ResponseParser",
                     "no protocol.version in response (old server?)",
                     server_protocol_version);
    } else {
      ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch,
                     "ResponseParser",
                     "response truncated before protocol.version",
                     server_protocol_version);
    }
  } else if (protocol_version_state == ProtocolVersionState::Invalid) {
    // A version line was present but malformed -- a different diagnosis from
    // an old server that never sends one. The payload was refused.
    ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch, "ResponseParser",
                   "invalid protocol.version value; payload refused",
                   server_protocol_version);
  } else if (protocol_version_state == ProtocolVersionState::Duplicate) {
    // More than one version field is malformed by definition. The first value
    // is kept authoritative; it is deliberately not reported as the winner.
    ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch, "ResponseParser",
                   "duplicate protocol.version field; payload refused",
                   server_protocol_version);
  } else if (protocol_version_state == ProtocolVersionState::Unsupported) {
    // Well-formed but not a dialect this client can validate: the payload was
    // refused before any deserialization.
    ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch, "ResponseParser",
                   "unsupported protocol.version; payload refused",
                   server_protocol_version);
  } else if (server_protocol_version != WEASEL_IPC_PROTOCOL_VERSION) {
    // Valid-but-unmatched should have been rejected as Unsupported; reaching
    // this line means the gate was bypassed. Keep the old gated trace as a
    // backstop.
    ReportIpcFault(IpcFaultCategory::ProtocolVersionMismatch, "ResponseParser",
                   "mismatch bypassed the version gate",
                   server_protocol_version);
    DEBUG << "weasel: IPC protocol version mismatch: client="
          << WEASEL_IPC_PROTOCOL_VERSION
          << " server=" << server_protocol_version << "\n";
  }

  if (!parsed_ok) {
    // The body did not parse. Describe the version state actually observed so
    // a truncated response is not misread as an old server.
    const char* version_desc = nullptr;
    switch (protocol_version_state) {
      case ProtocolVersionState::Missing:
        version_desc = "absent";
        break;
      case ProtocolVersionState::Invalid:
        version_desc = "invalid";
        break;
      case ProtocolVersionState::Unsupported:
        version_desc = "unsupported";
        break;
      case ProtocolVersionState::Duplicate:
        version_desc = "duplicate";
        break;
      case ProtocolVersionState::Truncated:
        version_desc = "truncated";
        break;
      case ProtocolVersionState::Valid:
        version_desc = "valid";
        break;
    }
    DEBUG << "weasel: IPC response did not parse; server protocol="
          << version_desc;
    if (protocol_version_state == ProtocolVersionState::Valid)
      DEBUG << "=" << server_protocol_version;
    DEBUG << "\n";
  }
}

bool ResponseParser::Feed(const std::wstring& line) {
  // ignore blank lines and comments
  if (line.empty() || line.find_first_of(L'#') == 0)
    return true;

  // The protocol handshake line is handled inline: it must be tracked for
  // every response, even when no other deserializer is active yet.
  const std::wstring kVersionKey = L"protocol.version";
  if (starts_with(line, kVersionKey)) {
    const std::wstring suffix = line.substr(kVersionKey.length());
    if (!suffix.empty() && suffix[0] != L'=')
      return true;  // e.g. protocol.version.extra: a distinct, ignored key
    const std::wstring value =
        suffix.empty() ? std::wstring() : suffix.substr(1);
    // Treat a second occurrence as malformed without ever applying its
    // value. The first version stays authoritative.
    if (!_ParseProtocolVersionValue(value)) {
      _ReportProtocolVersion(false);
      return false;
    }
    // The handshake line always "applies"; whether the advertised version is
    // acceptable is decided by the caller through protocol_version_state.
    return true;
  }

  Deserializer::KeyType key;
  std::wstring value;

  // extract key (split by L'.') and value
  std::wstring::size_type sep_pos = line.find_first_of(L'=');
  if (sep_pos == std::wstring::npos)
    return true;
  split(key, line.substr(0, sep_pos), L".");
  if (key.empty())
    return true;
  value = line.substr(sep_pos + 1);

  // first part of the key serve as action type
  std::wstring const& action = key[0];

  // get required action deserializer instance
  std::map<std::wstring, Deserializer::Ptr>::iterator i =
      deserializers.find(action);
  if (i == deserializers.end()) {
    // line ignored... since corresponding deserializer is not active
    // Unknown keys stay ignorable on purpose: an older client must keep
    // working against a newer server that adds header fields.
    return true;
  }

  // dispatch
  Deserializer::Ptr p = i->second;
  return p->Store(key, value);
}
