#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace weasel {

// Categories of IPC faults, ordered from protocol-level to unexpected.
enum class IpcFaultCategory {
  ProtocolError,            // malformed/truncated response stream
  ProtocolVersionMismatch,  // invalid or unsupported protocol.version
  DeserializeError,         // a payload could not be deserialized
  PipeError,                // pipe I/O failure or lost connection
  HandlerException,         // a response handler threw
  ResourceExhaustion,       // std::bad_alloc / out-of-memory
  UnexpectedException,      // anything else escaping an IPC boundary
};

constexpr int kIpcFaultCategoryCount = 7;

// One shared record per category: total occurrences, lines actually sent to
// the debug output, lines suppressed by the rate limiter, and the rate-limit
// window state. Everything is atomic because several TSF threads can hit a
// fault at the same time.
struct IpcFaultCounters {
  std::atomic<std::uint64_t> total[kIpcFaultCategoryCount] = {};
  std::atomic<std::uint64_t> logged[kIpcFaultCategoryCount] = {};
  std::atomic<std::uint64_t> suppressed[kIpcFaultCategoryCount] = {};
  std::atomic<ULONGLONG> window_start[kIpcFaultCategoryCount] = {};
};

inline IpcFaultCounters g_ipcFaultCounters;

// Rate limiting: the first faults of a category are always logged; after
// that at most one line per category per window. Counters keep counting
// either way, so a debugger (or a test) can read the totals.
constexpr std::uint64_t kIpcFaultFirstLogged = 5;
constexpr ULONGLONG kIpcFaultWindowMs = 10000;

namespace detail {
inline const char* IpcFaultCategoryName(IpcFaultCategory cat) {
  switch (cat) {
    case IpcFaultCategory::ProtocolError:
      return "ProtocolError";
    case IpcFaultCategory::ProtocolVersionMismatch:
      return "ProtocolVersionMismatch";
    case IpcFaultCategory::DeserializeError:
      return "DeserializeError";
    case IpcFaultCategory::PipeError:
      return "PipeError";
    case IpcFaultCategory::HandlerException:
      return "HandlerException";
    case IpcFaultCategory::ResourceExhaustion:
      return "ResourceExhaustion";
    case IpcFaultCategory::UnexpectedException:
      return "UnexpectedException";
  }
  return "Unknown";
}
}  // namespace detail

// Total number of faults recorded for a category (logged and suppressed).
inline std::uint64_t IpcFaultTotal(IpcFaultCategory cat) {
  const int idx = static_cast<int>(cat);
  if (idx < 0 || idx >= kIpcFaultCategoryCount)
    return 0;
  return g_ipcFaultCounters.total[idx].load(std::memory_order_relaxed);
}

// Record one fault. Never throws and never blocks: it only formats a
// fixed-size ASCII line and hands it to OutputDebugStringA.
//
// `site` is a short static string such as "TryDeserialize"; `what` a short
// reason such as exception().what() -- NEVER payload content (candidate text,
// style values or user input must not end up in the log). `protocol_version`
// is the version observed in the current response, or -1 when unknown.
inline void ReportIpcFault(IpcFaultCategory cat,
                           const char* site,
                           const char* what,
                           int protocol_version = -1) {
  try {
    const int idx = static_cast<int>(cat);
    if (idx < 0 || idx >= kIpcFaultCategoryCount)
      return;
    IpcFaultCounters& c = g_ipcFaultCounters;
    const std::uint64_t n = c.total[idx].fetch_add(1) + 1;

    bool may_log = n <= kIpcFaultFirstLogged;
    if (!may_log) {
      // Claim one line per window; losing racers only skip the output line.
      const ULONGLONG now = ::GetTickCount64();
      ULONGLONG start = c.window_start[idx].load(std::memory_order_relaxed);
      if (now < start + kIpcFaultWindowMs) {
        c.suppressed[idx].fetch_add(1, std::memory_order_relaxed);
      } else if (c.window_start[idx].compare_exchange_strong(start, now)) {
        may_log = true;
      } else {
        c.suppressed[idx].fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (!may_log)
      return;
    c.logged[idx].fetch_add(1, std::memory_order_relaxed);

    // Fixed buffers, no allocation, ASCII only. `what` is clamped so one
    // exception message cannot flood the trace.
    char line[320];
    char reason[128] = "unspecified";
    if (what && what[0])
      _snprintf_s(reason, _TRUNCATE, "%.120s", what);
    _snprintf_s(line, _TRUNCATE,
                "weasel: IPC fault [%s] at %s what=\"%s\" count=%llu "
                "tick=%llu ver=%d\n",
                detail::IpcFaultCategoryName(cat), site ? site : "?", reason,
                static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(::GetTickCount64()),
                protocol_version);
    ::OutputDebugStringA(line);
  } catch (...) {
    // Swallow everything: fault reporting must never become the fault.
  }
}

}  // namespace weasel
