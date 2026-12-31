// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone CPU test. Exercises sparse offsets without allocating GPU memory.
#include "../graphics/linux-host/region-blocks.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace tuxintosh::region;
constexpr uint64_t MiB = 1ull << 20, GiB = 1024 * MiB;
constexpr uint64_t base = 132 * MiB, tail = 256 * 1024;
constexpr uint64_t request = 12943360;

static void verify(const Ranges& ranges, const Ranges& owned, uint64_t end) {
  Ranges spans = ranges;
  spans.insert(owned.begin(), owned.end());
  assert(spans.size() == ranges.size() + owned.size());
  uint64_t cursor = base;
  for (auto [at, len] : spans) {
    assert(at == cursor && len > 0 && len <= end - cursor);
    cursor += len;
  }
  assert(cursor == end);
}

int main() {
  const uint64_t end = 9 * GiB - tail;
  const Ranges pristine{{base, end - base}};
  Ranges ranges = pristine, owned;
  uint64_t offset = 1;
  assert(!take(ranges, 0, 4096, &offset));
  assert(!take(ranges, 4096, 0, &offset));
  assert(!take(ranges, 4096, 3, &offset));
  assert(!take(ranges, UINT64_MAX, 4096, &offset));
  assert(offset == 1 && ranges == pristine);
  // Control pages and a full device's worth of separate buffers coexist.
  assert(take(ranges, 4096, 4096, &offset) && offset == base);
  owned.emplace(offset, 4096);
  for (unsigned i = 0; i < 128; ++i) {
    assert(take(ranges, 64 * MiB, MiB, &offset));
    if (!i) assert(offset > 4 * GiB);
    owned.emplace(offset, 64 * MiB);
  }
  for (unsigned i = 0; i < 3; ++i) {
    assert(take(ranges, request, 4096, &offset));
    owned.emplace(offset, request);
  }
  verify(ranges, owned, end);
  for (auto [at, len] : owned) release(ranges, at, len);
  owned.clear();
  assert(ranges == pristine);
  // Fragment, align, reuse and coalesce across the 32-bit boundary.
  std::mt19937 rng(20261231);
  for (unsigned i = 0; i < 20000; ++i) {
    if (owned.empty() || rng()%2) {
      uint64_t bytes = i%3 ? (rng()%4096+1)*4096 : request;
      uint64_t align = 4096ull << (rng()%10);
      if (take(ranges, bytes, align, &offset)) {
        assert(offset%align == 0 && owned.emplace(offset, bytes).second);
      }
    } else {
      auto it = std::next(owned.begin(), rng()%owned.size());
      release(ranges, it->first, it->second);
      owned.erase(it);
    }
    if (i%53 == 0) verify(ranges, owned, end);
  }
  for (auto [at, len] : owned) release(ranges, at, len);
  assert(ranges == pristine);
  assert(take(ranges, end-base, 4096, &offset) && ranges.empty());
  assert(!take(ranges, 4096, 4096, &offset));
  puts("PASS 8 GiB grants plus display space, alignment, reuse and coalescing");
}
