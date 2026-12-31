// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "iosurface.h"
#include "lock.h"
#include <cstring>
#include <map>
#include <new>

#if defined(__x86_64__) && __has_include("../graphics/reims-vgpu/guest/kext/src/RgfxGLSurfaces.hpp")
#include "../graphics/reims-vgpu/guest/kext/src/RgfxGLSurfaces.hpp"
#endif

// Apple's GL-over-Metal renderer uses two distinct IOGPU clients. SkyLight
// names and shapes a window surface; the GL context binds a drawable to it.
// Follow Reims' kext rules, handing the same IOSurfaces to GL and CoreAnimation.
// Window IDs are local to this process. Only the exported Mach rights travel.
namespace idroid::gl_drawable {
#ifdef RGFX_GL_SURFACES_HPP_
inline bool client(uint32_t type) {
  return type == kRgfxGLDrawableUserClientType || type == kRgfxGLSurfaceUserClientType;
}

struct Surface {
  RgfxGLSurface state;
  uint32_t ids[kRgfxGLSlots]{};

  void release(uint32_t mask) {
    for (unsigned i = 0; i < kRgfxGLSlots; ++i) {
      if (!(mask & (1u << i)) || !ids[i]) continue;
      iosurface::unhold(ids[i]);
      ids[i] = 0;
    }
  }

  int32_t update(uint32_t requests) {
    rgfxGLResetRequests(state, requests);
    release(rgfxGLPrune(state, state.made));
    const uint32_t remake = rgfxGLReshape(state);
    release(remake);
    int32_t status = 0;
    for (unsigned i = 0; i < kRgfxGLSlots; ++i) {
      if (!(remake & (1u << i))) continue;
      RgfxGLBuffer b{};
      if (!rgfxGLBufferOf(i, state.mode, state.width, state.height, b)) continue;
      iosurface::Props p{};
      p.width = b.width;
      p.height = b.height;
      p.pixel_format = b.format;
      p.bytes_per_element = b.bytesPerElement;
      uint32_t id;
      if (auto r = iosurface::create(p, id)) {
        state.made &= ~(1u << i);  // allow a later bind to retry
        status = r;
      } else {
        ids[i] = id;
      }
    }
    return status;
  }
};

struct Drawable {
  Surface* surface = nullptr;
  uint32_t requests = 0;
};

struct Registry {
  Lock lock;
  std::map<uint64_t, Surface> windows;
  std::map<uint64_t, Drawable> contexts;

  Surface* find(uint32_t id) {
    if (!id || id == kRgfxGLNoId) return nullptr;
    for (auto& [handle, s] : windows)
      if (s.state.id == id) return &s;
    return nullptr;
  }
  uint32_t others(Surface* s, uint32_t& requests, const Drawable* skip = nullptr) {
    uint32_t count = 0;
    for (auto& [handle, d] : contexts) {
      if (&d == skip || d.surface != s) continue;
      ++count;
      requests |= d.requests;
    }
    return count;
  }
  void detach(Drawable& d) {
    if (auto* s = d.surface) {
      d = {};
      uint32_t requests = 0;
      others(s, requests);
      s->update(requests);
    }
  }
};
inline Registry registry;

inline void after_fork() {
  // The child did not inherit the parent's IOSurface claims or locks.
  new (&registry) Registry();
}

inline bool open(uint64_t handle, uint32_t type) {
  Hold hold(registry.lock);
  if (type == kRgfxGLSurfaceUserClientType)
    return registry.windows.size() < 1024 && registry.windows.try_emplace(handle).second;
  return type == kRgfxGLDrawableUserClientType && registry.contexts.size() < 8192 &&
         registry.contexts.try_emplace(handle).second;
}

inline void close(uint64_t handle) {
  Hold hold(registry.lock);
  if (auto it = registry.windows.find(handle); it != registry.windows.end()) {
    for (auto& [h, d] : registry.contexts)
      if (d.surface == &it->second) d = {};
    it->second.release(~0u);
    registry.windows.erase(it);
  } else if (auto it = registry.contexts.find(handle); it != registry.contexts.end()) {
    registry.detach(it->second);
    registry.contexts.erase(it);
  }
}

inline int32_t method(uint64_t handle, uint32_t sel, const std::vector<uint64_t>& in,
                      const std::string& bytes, std::vector<uint64_t>& out, std::vector<uint8_t>& reply) {
  Hold hold(registry.lock);
  if (auto it = registry.windows.find(handle); it != registry.windows.end()) {
    Surface& s = it->second;
    if (in.size() != 2 || !out.empty() || !reply.empty()) return kRgfxGLBadArgument;
    if (sel == 7) {
      if (!bytes.empty() || !in[0] || in[0] == kRgfxGLNoId || in[0] > UINT32_MAX || in[1] > UINT32_MAX)
        return kRgfxGLBadArgument;
      auto* other = registry.find(in[0]);
      if (other && other != &s) return kRgfxGLBadArgument;
      uint32_t requests = 0;
      auto count = registry.others(&s, requests);
      if (auto r = rgfxGLSetIDMode(s.state, in[0], in[1], count)) return r;
      return s.update(requests);
    }
    if (sel == 9)
      return rgfxGLSetShape(s.state, in[0], in[1], reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    return kRgfxGLUnsupported;
  }
  auto it = registry.contexts.find(handle);
  if (it == registry.contexts.end()) return kRgfxGLBadArgument;
  Drawable& d = it->second;
  if (sel == 2 || sel == 3) {  // swap rect and interval; presentation is paced by CoreAnimation
    return in.size() == (sel == 2 ? 4 : 2) && bytes.empty() && out.empty() && reply.empty()
        ? kRgfxGLSuccess : kRgfxGLBadArgument;
  }
  if (sel == 5) {
    if (!d.surface || in.size() != 1 || out.size() != 1 || !bytes.empty() || !reply.empty())
      return kRgfxGLBadArgument;
    int slot = rgfxGLSlotOfIndex(in[0]);
    if (slot < 0 || !d.surface->ids[slot]) return kRgfxGLBadArgument;
    return iosurface::method(35, {d.surface->ids[slot], 0}, {}, nullptr, out, reply);
  }
  if (sel > 1) return kRgfxGLUnsupported;
  if (!in.empty() || !out.empty() || bytes.size() != sizeof(RgfxGLSetSurface) ||
      reply.size() != (sel ? sizeof(RgfxGLConfigStatus) : 0)) return kRgfxGLBadArgument;
  RgfxGLSetSurface arg;
  memcpy(&arg, bytes.data(), sizeof(arg));
  if (!rgfxGLDrawableModeTaken(arg.mode)) return kRgfxGLBadArgument;
  if (!arg.surfaceId) {
    registry.detach(d);
    return sel ? kRgfxGLError : kRgfxGLSuccess;
  }
  Surface* s = registry.find(arg.surfaceId);
  if (!s || arg.face || arg.level) return kRgfxGLBadArgument;
  if (arg.fixedSource) return kRgfxGLUnsupported;
  if (sel && arg.colorDepthMode != UINT32_MAX && ((s->state.mode ^ arg.colorDepthMode) & 15))
    return kRgfxGLError;
  uint32_t requests = 0;
  auto others = registry.others(s, requests, &d);
  if (others >= 8) return kRgfxGLBadArgument;
  if (s != d.surface) registry.detach(d);
  auto mode = rgfxGLDrawableModeOn(arg.mode, s->state.mode);
  s->state.mode = rgfxGLSurfaceModeWith(s->state.mode, mode, others);
  d = {s, rgfxGLDrawableRequestBits(mode)};
  if (auto r = s->update(requests | d.requests)) return r;
  if (sel) {
    RgfxGLConfigStatus result{};
    result.mode = s->state.mode;
    result.width = result.surfaceWidth = s->state.width;
    result.height = result.surfaceHeight = s->state.height;
    memcpy(reply.data(), &result, sizeof(result));
  }
  return 0;
}
#else
inline bool client(uint32_t) { return false; }
inline void after_fork() {}
inline bool open(uint64_t, uint32_t) { return false; }
inline void close(uint64_t) {}
inline int32_t method(uint64_t, uint32_t, const std::vector<uint64_t>&, const std::string&,
                      std::vector<uint64_t>&, std::vector<uint8_t>&) { return static_cast<int32_t>(0xe00002c7); }
#endif
}  // namespace idroid::gl_drawable
