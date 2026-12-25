// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "hostlink.h"

namespace idroid::hostlink {

// Apfelkern: one connection's last BGRX picture. A scan retains exactly the bytes
// it sends. The guest may draw again while the client is reading the previous update.
class PanelDamage {
 public:
  uint32_t x = 0, y = 0, width = 0, height = 0;

  void reset() { screen_width_ = screen_height_ = 0; }

  // The scanout is held only during capture. Skip unchanged rows, including their
  // padding, and widen the rectangle only for differences outside the bounds so far.
  bool capture(const Picture& p) {
    const size_t stride = size_t{p.width} * 4;
    if (!p.pixels || !p.width || !p.height || p.rgba16f || p.bytes_per_row < stride) return false;
    if (p.width != screen_width_ || p.height != screen_height_) {
      x = y = 0;
      width = screen_width_ = p.width;
      height = screen_height_ = p.height;
      image_.resize(stride * height);
      row_.resize(stride);
      if (p.bytes_per_row == stride) {
        memcpy(image_.data(), p.pixels, image_.size());
      } else {
        for (uint32_t i = 0; i < height; ++i)
          memcpy(image_.data() + i * stride, p.pixels + i * p.bytes_per_row, stride);
      }
      return true;
    }

    x = p.width;
    y = p.height;
    uint32_t right = 0, bottom = 0;
    for (uint32_t i = 0; i < p.height; ++i) {
      const uint8_t* src = p.pixels + i * p.bytes_per_row;
      uint8_t* last = image_.data() + i * stride;
      if (!memcmp(src, last, stride)) continue;
      if (x || right < p.width) {
        // The Intel scanout has no producer fence. Calculate bounds and update
        // the snapshot from the same copy, even if the guest repaints this row.
        memcpy(row_.data(), src, stride);
        src = row_.data();
        uint32_t a = 0, b = p.width;
        while (a + 16 <= x && !memcmp(src + a * 4, last + a * 4, 64)) a += 16;
        while (a < x && !memcmp(src + a * 4, last + a * 4, 4)) ++a;
        while (b >= right + 16 && !memcmp(src + b * 4 - 64, last + b * 4 - 64, 64)) b -= 16;
        while (b > right && !memcmp(src + b * 4 - 4, last + b * 4 - 4, 4)) --b;
        if (a >= b) continue;  // changed back between memcmp and the copy
        x = a;
        right = b;
      }
      if (y == p.height) y = i;
      bottom = i + 1;
      // The matching prefix and suffix already have the right bytes.
      memcpy(last + size_t{x} * 4, src + size_t{x} * 4, size_t{right - x} * 4);
    }
    if (!bottom) return false;
    width = right - x;
    height = bottom - y;
    return true;
  }

  struct Rows {
    const uint8_t* pixels;
    size_t stride;
  };

  // Send large rectangles straight from the snapshot. For narrow strips a
  // small copy costs less than importing hundreds of tiny iovecs in the kernel.
  Rows rows(std::vector<uint8_t>& scratch) const {
    const size_t stride = size_t{screen_width_} * 4;
    const uint8_t* start = image_.data() + y * stride + size_t{x} * 4;
    const size_t row = size_t{width} * 4;
    if (row == stride || row > 1024 || height < 8) return {start, stride};
    scratch.resize(row * height);
    for (uint32_t i = 0; i < height; ++i)
      memcpy(scratch.data() + i * row, start + i * stride, row);
    return {scratch.data(), row};
  }

 private:
  uint32_t screen_width_ = 0, screen_height_ = 0;
  std::vector<uint8_t> image_, row_;
};

}  // namespace idroid::hostlink
