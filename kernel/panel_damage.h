// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "hostlink.h"

namespace idroid::hostlink {

// Tuxintosh: one connection's last BGRX picture. A scan retains exactly the bytes
// it sends. The guest may draw again while the client is reading the previous update.
class PanelDamage {
 public:
  uint32_t x = 0, y = 0, width = 0, height = 0;

  void reset() {
    screen_width_ = screen_height_ = 0;
    external_ = nullptr;
    shared_runs_ = 0;
  }
  bool isExternal() const { return external_ != nullptr; }

  // Only offer the head's mapping after its previous reader has acknowledged
  // completion. It must remain readable and unchanged through the next capture
  // (even when passing nullptr), or until reset. Never retain the scanout.
  bool capture(const Picture& p, uint8_t* external = nullptr, size_t capacity = 0) {
    const size_t stride = size_t{p.width} * 4;
    if (!p.pixels || !p.width || !p.height || p.rgba16f || stride / 4 != p.width ||
        p.bytes_per_row < stride || p.height > SIZE_MAX / stride ||
        (p.height > 1 && p.bytes_per_row > (SIZE_MAX - stride) / (p.height - 1))) return false;
    const size_t bytes = stride * p.height;
    if (capacity < bytes) external = nullptr;
    // A normal connection begins on TCP. Retire that private backing
    // after a stable handoff, retaining it during repeated late ACKs.
    if (!external) shared_runs_ = 0;
    else if (external_ && shared_runs_ < 32 && ++shared_runs_ == 32)
      std::vector<uint8_t>().swap(image_);
    if (p.width != screen_width_ || p.height != screen_height_) {
      if (!external) image_.resize(bytes);
      row_.resize(stride);
      external_ = external;
      uint8_t* image = snapshot();
      x = y = 0;
      width = screen_width_ = p.width;
      height = screen_height_ = p.height;
      if (p.bytes_per_row == stride) {
        memcpy(image, p.pixels, bytes);
      } else {
        for (uint32_t i = 0; i < height; ++i)
          memcpy(image + i * stride, p.pixels + i * p.bytes_per_row, stride);
      }
      return true;
    }

    // Never modify an image still on display. For a slot switch compare
    // against the old snapshot and copy into the new slot in one L1d-hot pass
    // per row, deriving damage from the captured bytes even if the guest is
    // redrawing. Avoid full-frame multi-pass memcmp/memcpy sweeps that blow
    // out L2 cache and compete with unified-memory iGPUs on shared RAM.
    const bool switching = external != external_;
    const uint8_t* previous = snapshot();
    const bool ping_pong = switching && external && external_;
    uint8_t* image = nullptr;
    if (switching && !ping_pong) {
      if (!external) image_.resize(bytes);
      external_ = external;
      image = snapshot();
    } else if (!switching) {
      image = snapshot();
    }
    x = p.width;
    y = p.height;
    uint32_t right = 0, bottom = 0;
    for (uint32_t i = 0; i < p.height; ++i) {
      const uint8_t* src_in = p.pixels + i * p.bytes_per_row;
      const uint8_t* last = previous + i * stride;
      const uint8_t* src = src_in;
      if (switching) {
        if (ping_pong && !image) {
          if (!memcmp(src_in, last, stride)) continue;
          external_ = external;
          image = snapshot();
          if (i) memcpy(image, previous, size_t{i} * stride);
          memcpy(image + i * stride, src_in, stride);
          src = image + i * stride;
        } else {
          memcpy(image + i * stride, src_in, stride);
          src = image + i * stride;
          if (!memcmp(src, last, stride)) continue;
        }
      } else {
        if (!memcmp(src, last, stride)) continue;
      }
      // Most changed rows of a moving window fit inside the horizontal
      // range we already owe the client. If both margins still match the
      // snapshot, copying that range cannot change any unsent byte.
      const size_t left_bytes = size_t{x} * 4, end_bytes = size_t{right} * 4;
      if (x >= right ||
          (x && memcmp(src, last, left_bytes)) ||
          (right < p.width && memcmp(src + end_bytes, last + end_bytes, stride - end_bytes))) {
        // The Intel scanout has no producer fence. Calculate bounds and update
        // the snapshot from the same copy, even if the guest repaints this row.
        if (!switching) {
          memcpy(row_.data(), src, stride);
          src = row_.data();
        }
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
      if (!switching)
        memcpy(image + i * stride + size_t{x} * 4, src + size_t{x} * 4, size_t{right - x} * 4);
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
    const uint8_t* start = (external_ ? external_ : image_.data()) + y * stride + size_t{x} * 4;
    const size_t row = size_t{width} * 4;
    if (isExternal() || row == stride || row > 1024 || height < 8) return {start, stride};
    scratch.resize(row * height);
    for (uint32_t i = 0; i < height; ++i)
      memcpy(scratch.data() + i * row, start + i * stride, row);
    return {scratch.data(), row};
  }

 private:
  uint8_t* snapshot() { return external_ ? external_ : image_.data(); }
  unsigned shared_runs_ = 0;
  uint8_t* external_ = nullptr;
  uint32_t screen_width_ = 0, screen_height_ = 0;
  std::vector<uint8_t> image_, row_;
};

}  // namespace idroid::hostlink
