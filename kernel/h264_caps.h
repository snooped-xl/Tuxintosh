// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Reims wire v3, RgfxAccelerator::publishVideoCodecs, RgfxVideoCodecs.hpp
// (steelbrain/reims-vgpu, GPL-2.0-or-later OR LGPL-3.0-or-later).
// A kernel-only checkout still builds without a graphics tree. Do not guess
// capabilities on such a build or if the pinned wire declarations change.
#if defined(__x86_64__) && __has_include("../graphics/reims-vgpu/crates/reims-vgpu-graphics/include/reims_graphics_wire.h")
#include "../graphics/reims-vgpu/crates/reims-vgpu-graphics/include/reims_graphics_wire.h"
#endif

namespace tuxintosh::h264 {
inline bool requested(const char* mode) {
  return !mode || std::strcmp(mode, "1") == 0;
}

// The x86 driver expects AppleGVA to choose QP per frame, even when a VT
// client asks for AverageBitRate. The host must accept this specific mode.
// The vendor keys also cause VT to advertise H.264 decode, so require both
// directions. Do not infer one from the other, or from a generic CUDA GPU.
inline bool supports(const uint8_t* info, size_t length, size_t device, size_t video) {
#if defined(REIMS_GRAPHICS_WIRE_H) && defined(__x86_64__) && RGFX_VERSION == 3 && RGFX_DEVICE_INFO_VERSION == 3 && RGFX_VIDEO_CAPS_VERSION == 1
  if (!info || sizeof(RgfxDeviceInfo) != 11672 || sizeof(RgfxVideoCaps) != 1552 ||
      device != sizeof(RgfxDeviceInfo) || video != sizeof(RgfxVideoCaps) || length != device + video)
    return false;
  uint32_t version;
  std::memcpy(&version, info, sizeof version);
  if (version != RGFX_DEVICE_INFO_VERSION) return false;
  RgfxVideoCaps caps;
  std::memcpy(&caps, info + device, sizeof caps);
  if (caps.version != RGFX_VIDEO_CAPS_VERSION || caps.codec_count > RGFX_VIDEO_CAPS_CODECS ||
      caps.reserved_30c) return false;
  constexpr uint32_t profiles = RGFX_VIDEO_H264_BASELINE | RGFX_VIDEO_H264_MAIN | RGFX_VIDEO_H264_HIGH;
  bool encode = false, decode = false;
  for (uint32_t i = 0; i < caps.codec_count; ++i) {
    const auto& c = caps.codecs[i];
    if (c.codec != RGFX_VIDEO_CODEC_H264) continue;
    // A conservative gate for the two synthetic WebRTC targets. 1080p60
    // requires H.264 level 4.2 and may have an aligned coded height of 1088.
    if ((c.profiles & profiles) != profiles || !(c.formats & RGFX_VIDEO_FORMAT_NV12) ||
        c.max_level < 42 || c.min_size[0] > 1280 || c.min_size[1] > 720 ||
        c.max_size[0] < 1920 || c.max_size[1] < 1088)
      return false;
    if (c.direction == RGFX_VIDEO_DECODE && !decode) {
      decode = true;
    } else if (c.direction == RGFX_VIDEO_ENCODE && !encode) {
      const auto& e = caps.encode[i];
      if (e.reserved_0c || !(e.rate_controls & (1u << RGFX_VIDEO_RATE_CQP))) return false;
      encode = true;
    } else {
      return false;  // unsupported direction or ambiguous duplicate listing
    }
  }
  return encode && decode;
#else
  (void)info; (void)length; (void)device; (void)video;
  return false;
#endif
}
}  // namespace tuxintosh::h264
