// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstring>

namespace tuxintosh::display {
// In a partially repainted native glass scene, the cached intermediate can
// retain pixels sampled before the latest background change. Keep the native
// effect and request a new backdrop only in the accelerated compositor.
// This is an optional default. Explicit settings always win.
inline const char* backdrop_default(const char* target, bool glass, const char* request,
                                    const char* const* defaults, int count) {
  if (!glass || !request || std::strcmp(request, "1") || !target) return nullptr;
  constexpr char base[] = "/System/Library/PrivateFrameworks/SkyLight.framework/";
  constexpr char key[] = "CA_DISABLE_BACKDROP_CACHE=";
  if (std::strncmp(target, base, sizeof(base) - 1)) return nullptr;
  const auto* suffix = target + sizeof(base) - 1;
  if (std::strcmp(suffix, "Resources/WindowServer") &&
      std::strcmp(suffix, "Versions/A/Resources/WindowServer") &&
      std::strcmp(suffix, "Versions/Current/Resources/WindowServer")) return nullptr;
  for (int i = 0; i < count; ++i)
    if (!std::strncmp(defaults[i], key, sizeof(key) - 1)) return nullptr;
  return "CA_DISABLE_BACKDROP_CACHE=1";
}
}  // namespace tuxintosh::display
