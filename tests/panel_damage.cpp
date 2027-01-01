// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 -O2 tests/panel_damage.cpp -o build/panel-damage-test

#include "../kernel/panel_damage.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>

// A window with stable interior rows, interrupted by one expansion at each
// edge. Old pixels in the margins and scanout padding must never be sent.
static void moving_window(uint32_t padding) {
  using namespace idroid::hostlink;
  constexpr uint32_t w = 1920, h = 32;
  const uint32_t stride = w * 4 + padding;
  std::vector<uint8_t> src(stride * h), scratch;
  Picture frame{src.data(), w, h, stride, false};
  PanelDamage damage;
  assert(damage.capture(frame));
  for (uint32_t step = 0; step < 3; ++step) {
    const uint32_t left = 200 - step * 100, end = 1720 + step * 100;
    for (uint32_t row = 0; row < h; ++row) {
      auto* p = src.data() + row * stride;
      memset(p + w * 4, 0x80 + step, padding);
      if (row < 2 || row > 29 || row == 15) continue;
      const uint32_t a = row == 12 ? left : 240;
      const uint32_t b = row == 22 ? end : 1680;
      memset(p + a * 4, step + 1, (b - a) * 4);
    }
    assert(damage.capture(frame));
    assert(damage.x == left && damage.width == end - left);
    assert(damage.y == 2 && damage.height == 28);
    auto present = damage.rows(scratch);
    const auto saved = src;
    memset(src.data(), 0xff, src.size());
    for (uint32_t i = 0; i < damage.height; ++i)
      assert(!memcmp(present.pixels + i * present.stride,
                     saved.data() + (i + damage.y) * stride + left * 4, damage.width * 4));
    std::copy(saved.begin(), saved.end(), src.begin());
    assert(!damage.capture(frame));
  }
}

// A busy reader keeps the previous mapping immutable. Fall back to the
// private buffer, then reuse the mapping without losing intervening deltas.
static void busy_reader(uint32_t padding) {
  using namespace idroid::hostlink;
  constexpr uint32_t w = 67, h = 21, stride = w * 4, bytes = stride * h;
  const uint32_t pitch = stride + padding;
  std::vector<uint8_t> src(pitch * h), storage(bytes + 2, 0x5a), scratch;
  uint8_t* external = storage.data() + 1;
  Picture frame{src.data(), w, h, pitch, false};
  PanelDamage damage;
  assert(damage.capture(frame, external, bytes));
  assert(damage.isExternal() && damage.rows(scratch).pixels == external);
  assert(damage.rows(scratch).stride == stride);
  const auto pending = storage;
  // A stale ACK or an undersized backing must not modify the pending image.
  for (uint32_t i = 3; i < 17; ++i) src[i * pitch + 20] ^= 0x55;
  assert(damage.capture(frame));
  assert(!damage.isExternal() && storage == pending);
  assert(damage.x == 5 && damage.y == 3 && damage.width == 1 && damage.height == 14);
  auto rows = damage.rows(scratch);
  assert(rows.stride == 4 && rows.pixels == scratch.data());
  for (uint32_t i = 0; i < damage.height; ++i) assert(rows.pixels[i * 4] == 0x55);
  src[3] = 0xaf;
  assert(damage.capture(frame, external, bytes - 1));
  assert(!damage.isExternal() && storage == pending);
  assert(damage.x == 0 && damage.y == 0 && damage.width == 1 && damage.height == 1);
  // ACK received. The new delta is narrow but the entire packed snapshot
  // must include both updates that were sent via private storage.
  for (uint32_t i = 1; i < h; ++i) src[i * pitch + 35] = 0x9a;
  scratch.clear();
  assert(damage.capture(frame, external, bytes));
  assert(damage.isExternal() && damage.x == 8 && damage.y == 1);
  assert(damage.width == 1 && damage.height == h - 1);
  rows = damage.rows(scratch);
  assert(rows.stride == stride && rows.pixels == external + stride + 32 && scratch.empty());
  for (uint32_t i = 0; i < h; ++i)
    assert(!memcmp(external + i * stride, src.data() + i * pitch, stride));
  const auto saved = storage;
  src[35 + pitch] = 0x44;
  assert(rows.pixels[3] == 0x9a);
  src[35 + pitch] = 0x9a;
  // Even an unchanged scan may coincide with a change of backing.
  assert(!damage.capture(frame, external, bytes - 1));
  assert(!damage.isExternal() && storage == saved);
  assert(!damage.capture(frame, external, bytes));
  assert(damage.isExternal() && storage == saved);
  // Reconfigure while the reader is still busy. A truncated pitch must
  // leave the old snapshot intact. Reset forces the next complete frame.
  frame.bytes_per_row = stride - 1;
  assert(!damage.capture(frame) && damage.isExternal());
  assert(storage == saved);
  frame.bytes_per_row = pitch;
  --frame.width;
  assert(damage.capture(frame) && !damage.isExternal() && storage == saved);
  assert(damage.width == w - 1 && damage.height == h && !damage.x && !damage.y);
  assert(!damage.capture(frame, external, bytes) && damage.isExternal());
  damage.reset();
  assert(!damage.isExternal());
  ++frame.width;
  assert(damage.capture(frame, external, bytes));
  assert(damage.width == w && damage.height == h && storage == saved);
  assert(storage.front() == 0x5a && storage.back() == 0x5a);
  // Re-enter TCP fallback after the startup allocation was reclaimed.
  for (int i = 0; i < 40; ++i) assert(!damage.capture(frame, external, bytes));
  const auto held = storage;
  src[0] ^= 0x80;
  assert(damage.capture(frame) && !damage.isExternal() && storage == held);
  assert(damage.x == 0 && damage.y == 0 && damage.width == 1 && damage.height == 1);

  // Ping-pong between two distinct shared-memory slots: unchanged scans must
  // not overwrite the alternate slot, and partial changes must populate the
  // full snapshot in the new slot in one pass.
  std::vector<uint8_t> slot_a(bytes, 0x11), slot_b(bytes, 0x22);
  damage.reset();
  assert(damage.capture(frame, slot_a.data(), bytes) && damage.isExternal());
  const auto untouched_b = slot_b;
  assert(!damage.capture(frame, slot_b.data(), bytes));
  assert(slot_b == untouched_b);
  src[5 * pitch + 12] ^= 0x33;
  assert(damage.capture(frame, slot_b.data(), bytes) && damage.isExternal());
  assert(damage.x == 3 && damage.y == 5 && damage.width == 1 && damage.height == 1);
  for (uint32_t i = 0; i < h; ++i)
    assert(!memcmp(slot_b.data() + i * stride, src.data() + i * pitch, stride));
  assert(!damage.capture(frame, slot_a.data(), bytes));
}

int main() {
  using namespace idroid::hostlink;
  moving_window(0);
  moving_window(128);
  busy_reader(0);
  busy_reader(128);
  std::mt19937 random(0x49444258);
  PanelDamage damage;
  std::vector<uint8_t> scratch;
  for (uint32_t width : {1, 15, 16, 17, 31, 32, 33, 129, 1440}) {
    const uint32_t height = 17, stride = width * 4 + 8;
    std::vector<uint8_t> source(stride * height), display(source.size());
    Picture frame{source.data(), width, height, stride, false};
    for (int step = 0; step < 200; ++step) {
      if (step == 100) damage.reset();
      const bool full = step == 0 || step == 100;
      uint32_t x = full ? 0 : width, y = full ? 0 : height;
      uint32_t end_x = full ? width : 0, end_y = full ? height : 0;
      // One change per row, in reverse row order. Include single pixels and both edges.
      const uint32_t count = step % 7;
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t col = step == 1 ? 0 : step == 8 ? width - 1 : random() % width;
        const uint32_t row = height - 1 - i * 2;
        source[row * stride + col * 4 + random() % 4] ^= 0x81;
        x = std::min(x, col);
        y = std::min(y, row);
        end_x = std::max(end_x, col + 1);
        end_y = std::max(end_y, row + 1);
      }
      source[stride - 1] ^= 0xff;  // Changes in padding do not reach the wire.
      const bool updated = damage.capture(frame);
      assert(updated == (count > 0 || full));
      if (!updated) continue;
      assert(damage.x == x && damage.y == y);
      assert(damage.width == end_x - x && damage.height == end_y - y);
      // A repaint between releasing the scanout and sending must not change the payload.
      source[y * stride + x * 4] ^= 0xff;
      const auto rows = damage.rows(scratch);
      for (uint32_t i = y; i < end_y; ++i) {
        memcpy(display.data() + i * stride + x * 4, rows.pixels + (i - y) * rows.stride, damage.width * 4);
      }
      source[y * stride + x * 4] ^= 0xff;
      for (uint32_t i = 0; i < height; ++i)
        assert(!memcmp(display.data() + i * stride, source.data() + i * stride, width * 4));
      assert(!damage.capture(frame));
    }
  }
  puts("BGRX damage tests passed");
}
