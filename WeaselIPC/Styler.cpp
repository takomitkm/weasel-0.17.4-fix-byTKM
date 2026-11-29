#include "stdafx.h"
#include "Deserializer.h"
#include "Styler.h"

using namespace weasel;

Styler::Styler(weasel::ResponseParser* pTarget) : Deserializer(pTarget) {}

Styler::~Styler() {}

bool Styler::Store(weasel::Deserializer::KeyType const& key,
                   std::wstring const& value) {
  if (!m_pTarget->p_style)
    return true;

  UIStyle& sty = *m_pTarget->p_style;
  try {
    std::wstringstream ss(value);
    boost::archive::text_wiarchive ia(ss);
    // Deserialize into a temporary and publish it only on full success; a
    // half-updated UIStyle would otherwise leak into the candidate UI. The
    // failure is also reported to the parser so the whole response fails
    // instead of being misreported as success.
    UIStyle temp = sty;
    if (!TryDeserialize(ia, temp))
      return false;
    sty = temp;
  } catch (const std::bad_alloc&) {
    // Stream/archive construction threw: leave the style unchanged.
    ReportIpcFault(IpcFaultCategory::ResourceExhaustion, "Styler::Store",
                   "std::bad_alloc");
    return false;
  } catch (const std::exception& e) {
    ReportIpcFault(IpcFaultCategory::DeserializeError, "Styler::Store",
                   e.what());
    return false;
  } catch (...) {
    ReportIpcFault(IpcFaultCategory::UnexpectedException, "Styler::Store",
                   "non-standard exception");
    return false;
  }
  return true;
}

weasel::Deserializer::Ptr Styler::Create(weasel::ResponseParser* pTarget) {
  return Deserializer::Ptr(new Styler(pTarget));
}
