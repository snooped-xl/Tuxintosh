// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <utility>

namespace tuxintosh::h264 {
// Match the x86 Reims vendor driver's family ID and VT ranking, not the
// physical display's reported model. Publish the four keys together.
template<class Value, class String>
inline void publish(Value& props, String str) {
  auto number = [](uint64_t n, uint32_t bits) {
    Value v;
    v.t = Value::kNumber;
    v.num = n;
    v.bits = bits;
    return v;
  };
  Value ratings;
  ratings.t = Value::kDict;
  ratings.dict.emplace_back("VTRating", number(350, 32));
  ratings.dict.emplace_back("VTQualityRating", number(50, 32));
  props.dict.emplace_back("IODVDBundleName", str("reims-graphics"));
  props.dict.emplace_back("IOGVACodec", str("RgfxVideo"));
  props.dict.emplace_back("IOVARendererID", number(0x1020004, 64));
  props.dict.emplace_back("IOGVAH264EncodeCapabilities", std::move(ratings));
}
}  // namespace tuxintosh::h264
