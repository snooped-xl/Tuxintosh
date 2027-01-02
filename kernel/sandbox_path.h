// SPDX-License-Identifier: GPL-3.0-or-later

// App Sandbox container confinement for resolved guest paths.
#pragma once
#include <cstring>

namespace idroid::sandbox {

inline const char* skip_private(const char* path) {
  return !std::strncmp(path, "/private/", 9) ? path + 8 : path;
}

inline bool under(const char* path, const char* root) {
  const size_t n = std::strlen(root);
  return !std::strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

// Read-only real-home paths that macOS's application.sb allows to every App Sandbox
// process without an entitlement (fonts, colors, keyboard layouts, shared preferences and
// other small user-level resources). Writable ones are listed separately below.
inline bool home_read_exception(const char* rel) {
  static constexpr const char* kRead[] = {
      "/.CFUserTextEncoding",
      "/.Trash",
      "/Library/Audio",
      "/Library/Audio/Sounds",
      "/Library/ColorPickers",
      "/Library/Colors",
      "/Library/ColorSync",
      "/Library/Components",
      "/Library/Compositions",
      "/Library/Dictionaries",
      "/Library/Filters",
      "/Library/FontCollections",
      "/Library/Fonts",
      "/Library/Input Methods",
      "/Library/KeyBindings",
      "/Library/Keychains",
      "/Library/Keyboard Layouts",
      "/Library/PDF Services",
      "/Library/Preferences/com.apple.DownloadAssessment.plist",
      "/Library/Preferences/com.apple.LaunchServices/com.apple.LaunchServices.plist",
      "/Library/Preferences/com.apple.security.plist",
      "/Library/Preferences/com.apple.security_common.plist",
      "/Library/QuickLook",
      "/Library/QuickTime",
      "/Library/Sounds",
      "/Library/Spelling",
  };
  for (const char* path : kRead)
    if (under(rel, path)) return true;
  return false;
}

inline bool home_write_exception(const char* rel) {
  static constexpr const char* kWrite[] = {
      "/.Trash",
      "/Library/Colors",
      "/Library/FontCollections",
      "/Library/Spelling",
  };
  for (const char* path : kWrite)
    if (under(rel, path)) return true;
  return false;
}

// A sandboxed process with a user container sees its own container as home. Other paths
// below the user's home are outside the sandbox except for the shared resources above;
// system paths and paths outside that home are left to the profile. Processes without a
// container or without a sandbox keep their previous unrestricted behavior.
inline bool allows(bool sandboxed, const char* container, const char* guest_path,
                   bool write = false) {
  if (!sandboxed || !container || !container[0] || !guest_path || guest_path[0] != '/')
    return true;
  static constexpr const char* kContainers = "/Library/Containers/";
  const char* mark = std::strstr(container, kContainers);
  if (!mark || mark == container) return true;
  char home[1024];
  const size_t n = static_cast<size_t>(mark - container);
  if (n >= sizeof home) return true;
  std::memcpy(home, container, n);
  home[n] = 0;
  const char* path = skip_private(guest_path);
  if (!under(path, skip_private(home))) return true;
  if (under(path, skip_private(container))) return true;
  const char* rel = path + std::strlen(skip_private(home));
  if (home_read_exception(rel)) return !write || home_write_exception(rel);
  return false;
}

}  // namespace idroid::sandbox
