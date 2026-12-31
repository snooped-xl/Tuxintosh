// SPDX-License-Identifier: GPL-3.0-or-later
#include "../kernel/window_backdrop.h"
#include <cassert>
#include <cstdio>
int main() {
  using tuxintosh::display::backdrop_default;
  const char* ws = "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer";
  const char* canonical = "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer";
  const char* other = "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServerHelper";
  const char* defaults[17];
  for (auto& item : defaults) item = "CA_DISABLE_BACKDROP_CACHE_SOMETHING=0";
  assert(!backdrop_default(ws, false, "1", nullptr, 0));
  assert(!backdrop_default(ws, true, nullptr, nullptr, 0));
  assert(!backdrop_default(ws, true, "0", nullptr, 0));
  assert(!backdrop_default(other, true, "1", nullptr, 0));
  assert(!backdrop_default("/tmp/WindowServer", true, "1", nullptr, 0));
  const char* setting = backdrop_default(ws, true, "1", defaults, 17);
  assert(setting && !std::strcmp(setting, "CA_DISABLE_BACKDROP_CACHE=1"));
  assert(backdrop_default(canonical, true, "1", nullptr, 0));
  defaults[15] = "CA_DISABLE_BACKDROP_CACHE=0";
  assert(!backdrop_default(ws, true, "1", defaults, 17));
  std::puts("OK native backdrop selection, software fallback, paths and existing overrides");
}
