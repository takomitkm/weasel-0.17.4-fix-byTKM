#pragma once
#include <ResponseParser.h>
#include <IpcFaultReporter.h>
#include <exception>
#include <functional>

namespace weasel {

template <typename T>
bool TryDeserialize(boost::archive::text_wiarchive& ia, T& t) {
  // A version/ABI mismatch between WeaselServer.exe and weasel.dll must never
  // let an exception escape into the host's UI/TSF callbacks (that surfaces as
  // 0xc000041d and crashes the host). Report success/failure to the caller
  // instead of swallowing it: the caller deserializes into a temporary and
  // commits it only on success, so a half-updated object is never published.
  // Do not show a modal here: a blocking MessageBoxA on the host thread caused
  // issue #1949.
  try {
    ia >> t;
    return true;
  } catch (const std::bad_alloc&) {
    // Out of memory is a resource problem, not a malformed payload: it gets
    // its own category so it is not misread as a deserialize error.
    ReportIpcFault(IpcFaultCategory::ResourceExhaustion, "TryDeserialize",
                   "std::bad_alloc");
    return false;
  } catch (const boost::archive::archive_exception& e) {
    ReportIpcFault(IpcFaultCategory::DeserializeError, "TryDeserialize",
                   e.what());
    return false;
  } catch (const std::exception& e) {
    ReportIpcFault(IpcFaultCategory::DeserializeError, "TryDeserialize",
                   e.what());
    return false;
  } catch (...) {
    ReportIpcFault(IpcFaultCategory::UnexpectedException, "TryDeserialize",
                   "non-standard exception");
    return false;
  }
}
class Deserializer {
 public:
  typedef std::vector<std::wstring> KeyType;
  typedef std::shared_ptr<Deserializer> Ptr;
  typedef std::function<Ptr(ResponseParser* pTarget)> Factory;

  Deserializer(ResponseParser* pTarget) : m_pTarget(pTarget) {}
  virtual ~Deserializer() {}
  // Apply one "key=value" line. Returns false when the line could not be
  // applied (e.g. a malformed boost archive payload). The parser treats that
  // as a failure of the whole response instead of reporting a partial
  // success, and stops dispatching the lines that follow.
  virtual bool Store(KeyType const& key, std::wstring const& value) {
    return true;
  }

  static void Initialize(ResponseParser* pTarget);
  static void Define(std::wstring const& action, Factory factory);
  static bool Require(std::wstring const& action, ResponseParser* pTarget);

 protected:
  ResponseParser* m_pTarget;

 private:
  static std::map<std::wstring, Factory> s_factories;
};

}  // namespace weasel
