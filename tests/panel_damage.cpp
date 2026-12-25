// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 -O2 tests/panel_damage.cpp -o build/panel-damage-test

#include "../kernel/panel_damage.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>

int main() {
  using namespace idroid::hostlink;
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
