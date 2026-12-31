// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>

namespace tuxintosh::region {
using Ranges = std::map<uint64_t, uint64_t>;

// The caller holds blocks_lock_. Carve large buffers from the high end
// so small persistent control blocks don't split reusable texture spans.
// Both directions search the entire list. There is no quota per class.
inline bool take(Ranges& ranges, uint64_t bytes, uint64_t align, uint64_t* offset) {
  if (!bytes || !align || (align & (align - 1))) return false;
  const bool high = bytes >= (1ull << 20);
  auto cursor = high ? ranges.end() : ranges.begin();
  while (cursor != (high ? ranges.begin() : ranges.end())) {
    const auto it = high ? --cursor : cursor++;
    const auto [lo, len] = *it;
    if (bytes > len || len > UINT64_MAX - lo) continue;
    const uint64_t mask = align - 1;
    const uint64_t last = lo + len - bytes;
    const uint64_t at = high ? last & ~mask : (lo + mask) & ~mask;
    if (at < lo || at > last) continue;
    ranges.erase(it);
    if (at != lo) ranges.emplace(lo, at - lo);
    if (at != last) ranges.emplace(at + bytes, last - at);
    *offset = at;
    return true;
  }
  return false;
}

inline void release(Ranges& ranges, uint64_t offset, uint64_t bytes) {
  auto next = ranges.lower_bound(offset);
  if (next != ranges.end() && next->first == offset + bytes) {
    bytes += next->second;
    next = ranges.erase(next);
  }
  if (next != ranges.begin()) {
    auto prev = std::prev(next);
    if (prev->first + prev->second == offset) {
      prev->second += bytes;
      return;
    }
  }
  ranges.emplace_hint(next, offset, bytes);
}
}  // namespace tuxintosh::region
