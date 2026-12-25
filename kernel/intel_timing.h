// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: apply the selected Intel mode in memory only. These are the
// registry keys and VESA EDID 1.4 fields prepared by fwprep/intel_registry.go.
// The virtual display has one timing. The Linux physical mode is independent.
void intel_mode(uint32_t w, uint32_t h, uint32_t hz) {
  if (w < 320 || h < 320 || w > 4095 || h > 4095 || !hz) return;
  // The virtual connector's 16-bit detailed timing field is in 10 kHz
  // units. Keep the established mode through 280 Hz. A narrow synthetic
  // blanking interval fits 1080p300 (653.4 MHz) without clock truncation.
  const bool compact = (uint64_t(w) + 160) * (h + 45) * hz > 655350000ull;
  const unsigned hb = compact ? 60 : 160, vb = compact ? 20 : 45;
  const uint64_t clock = uint64_t(w + hb) * (h + vb) * hz;
  const uint64_t dclock = (clock + 5000) / 10000;
  if (!dclock || dclock > 65535) return;
  uint32_t mm_w = 530, mm_h = (530u * h + w / 2) / w;
#ifdef __x86_64__
  const bool physical = apfelkern::pc::width_mm && apfelkern::pc::height_mm;
  if (physical) {
    mm_w = apfelkern::pc::width_mm;
    mm_h = apfelkern::pc::height_mm;
  }
#else
  constexpr bool physical = false;
#endif
  for (auto& fb : g_nodes) {
    if (fb.cls != "IONDRVFramebuffer") continue;
    set_prop(fb.props, "IOFBWidth", make_num(w, 32));
    set_prop(fb.props, "IOFBHeight", make_num(h, 32));
    set_prop(fb.props, "IOFBMemorySize", make_num(uint64_t(w) * h * 4));
    // Both counts include blanking, as in IOFramebuffer's reported clock.
    set_prop(fb.props, "IOFBCurrentPixelCount", make_num(clock/hz));
    set_prop(fb.props, "IOFBCurrentPixelCountReal", make_num(clock/hz));
    set_prop(fb.props, "IOFBCurrentPixelClock", make_num(clock));
    for (int connector : fb.children) {
      for (int display : g_nodes[connector].children) {
        // Apfelkern: keep IOGraphicsTypes.h's millimeter properties and
        // both EDIDs consistent with the framebuffer's mode information.
        if (physical && conforms(g_nodes[display], "IODisplay")) {
          set_prop(g_nodes[display].props, "DisplayHorizontalImageSize", make_num(mm_w, 32));
          set_prop(g_nodes[display].props, "DisplayVerticalImageSize", make_num(mm_h, 32));
        }
#ifdef __x86_64__
        // Apfelkern: identify the selected external panel. Retain only one
        // synthetic timing and do not expose a physical monitor serial.
        using namespace apfelkern::pc;
        if (screen_name[0] && conforms(g_nodes[display], "IODisplay")) {
          Value& props = g_nodes[display].props;
          set_prop(props, "DisplayVendorID", make_num(vendor_id, 32));
          set_prop(props, "DisplayProductID", make_num(product_id, 32));
          Value flags;
          flags.t = Value::kData;
          flags.s.assign(4, 0);
          set_prop(props, "IODisplayConnectFlags", std::move(flags));
          for (auto& [key, val] : props.dict) {
            if (key == "IODisplayPrefsKey" && val.s.size() >= 13 && val.s.compare(val.s.size() - 13, 13, "-756e6b6e-717") == 0) {
              char suffix[24];
              snprintf(suffix, sizeof suffix, "-%x-%x", vendor_id, product_id);
              val.s.replace(val.s.size() - strlen("-756e6b6e-717"), std::string::npos, suffix);
            }
          }
        }
#endif
        for (auto& [key, val] : g_nodes[display].props.dict) {
          if ((key != "IODisplayEDID" && key != "IODisplayEDIDOriginal") ||
              val.t != Value::kData || val.s.size() != 128) continue;
          auto* edid = reinterpret_cast<uint8_t*>(val.s.data());
#ifdef __x86_64__
          if (screen_name[0]) {
            edid[8] = vendor_id >> 8; edid[9] = uint8_t(vendor_id);
            edid[10] = uint8_t(product_id); edid[11] = product_id >> 8;
            memset(edid + 77, ' ', 13);
            const size_t len = strlen(screen_name);
            memcpy(edid + 77, screen_name, len);
            if (len < 13) edid[77 + len] = 10;
          }
#endif
          auto* d = edid + 54;
          d[0] = uint8_t(dclock); d[1] = uint8_t(dclock >> 8);
          d[2] = uint8_t(w); d[3] = hb; d[4] = uint8_t((w >> 8) << 4);
          d[5] = uint8_t(h); d[6] = vb; d[7] = uint8_t((h >> 8) << 4);
          d[8] = compact ? 8 : 48; d[9] = 32; d[10] = 0x35; d[11] = 0;
          edid[21] = uint8_t((mm_w + 5) / 10); edid[22] = uint8_t((mm_h + 5) / 10);
          d[12] = uint8_t(mm_w); d[13] = uint8_t(mm_h);
          d[14] = uint8_t((mm_w >> 8) << 4 | (mm_h >> 8));
          uint8_t sum = 0;
          for (size_t k = 0; k < 127; ++k) sum += edid[k];
          edid[127] = static_cast<uint8_t>(-sum);
        }
      }
    }
    ILOG(kFrames, "intel display: %ux%u at %u Hz, clock %llu Hz", w,h,hz,
         static_cast<unsigned long long>(clock));
  }
}
