// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdio>
#include <cstring>
#include <string_view>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "path.h"
#include "proc.h"

namespace idroid::video {
enum class Driver { none, realtime, launcherGL };
inline constexpr char kVideoBinding[] =
    "DYLD_INSERT_LIBRARIES=/Library/Application Support/Apfelkern/TuxRealtimeVideo.dylib";
inline constexpr char kGLBinding[] =
    "DYLD_INSERT_LIBRARIES=/Library/Application Support/Apfelkern/TuxLauncherGL.dylib";

// Decide from the selected Mach-O slice, never an app name or its install
// location. Read only a bounded LC_LOAD_* dependency name. Electron places
// WebRTC in its framework, so only its renderer needs this compatibility.
enum class MediaLink : uint8_t { none, browser, direct };

inline MediaLink mediaLink(uint32_t cmd, const uint8_t* bytes, uint32_t size) {
  if ((cmd != 0xc && cmd != 0x80000018 && cmd != 0x80000023 &&
       cmd != 0x8000001f && cmd != 0x20) || size < 25) return MediaLink::none;
  uint32_t pos;
  memcpy(&pos, bytes+8, sizeof pos);
  if (pos < 24 || pos >= size) return MediaLink::none;
  const char* start = reinterpret_cast<const char*>(bytes+pos);
  const char* end = static_cast<const char*>(memchr(start, 0, size-pos));
  if (!end) return MediaLink::none;
  std::string_view path(start, end-start);
  const size_t slash = path.rfind('/');
  if (slash == path.npos) return MediaLink::none;
  auto name = path.substr(slash+1);
  if (name == "VideoToolbox" || name == "ScreenCaptureKit" ||
      name == "WebRTC" || name == "LiveKitWebRTC") return MediaLink::direct;
  if (name == "Electron Framework" || name == "Chromium Framework")
    return MediaLink::browser;
  return MediaLink::none;
}

inline Driver driverFor(const char* exe, MediaLink links = MediaLink::none,
                        int argc = 0, const char* const* argv = nullptr,
                        const char* const* env = nullptr) {
  if (!strcmp(exe, "/Applications/Minecraft.app/Contents/MacOS/launcher")) return Driver::launcherGL;
  // Dynamic-only clients may explicitly request the same narrowly scoped retry.
  for (auto p = env; p && *p; ++p) {
    if (!strcmp(*p, "TUX_REALTIME_VIDEO=0")) return Driver::none;
    if (!strcmp(*p, "TUX_REALTIME_VIDEO=1")) return Driver::realtime;
  }
  if (links == MediaLink::direct) return Driver::realtime;
  // A Chromium helper can load the browser framework only after launch.
  // Check both the role and its nested helper layout in that case.
  bool renderer = false, client = false;
  constexpr std::string_view prefix = "--renderer-client-id=";
  for (int i = 1; argv && i < argc && argv[i]; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--type=renderer") renderer = true;
    if (arg.substr(0, prefix.size()) == prefix) {
      auto id = arg.substr(prefix.size());
      client = !id.empty() && id.size() <= 10 && id.find_first_not_of("0123456789") == id.npos;
    }
  }
  if (!renderer) return Driver::none;
  if (links == MediaLink::browser) return Driver::realtime;
  if (client && exe[0] == '/') {
    const char* nested = strstr(exe, ".app/Contents/Frameworks/");
    if (nested && strstr(nested + 1, ".app/Contents/MacOS/")) return Driver::realtime;
  }
  return Driver::none;
}

// A guest copy is optional. Accept only this kernel package's exact build,
// never a symlink, editable replacement or library from another installation.
inline bool matchingDriver(int file, int reference) {
  struct stat a{}, b{};
  if (fstat(file, &a) || fstat(reference, &b) || !S_ISREG(a.st_mode) || !S_ISREG(b.st_mode) ||
      a.st_size != b.st_size || a.st_size < 4096 || a.st_size > 262144 ||
      (a.st_mode & 0022) || (b.st_mode & 0022) || a.st_nlink != 1) return false;
  char left[4096], right[4096];
  for (off_t off = 0; off < a.st_size; off += sizeof left) {
    ssize_t chunk = a.st_size - off;
    if (chunk > static_cast<ssize_t>(sizeof left)) chunk = sizeof left;
    if (pread(file, left, chunk, off) != chunk || pread(reference, right, chunk, off) != chunk ||
        memcmp(left, right, chunk)) return false;
  }
  return true;
}

// The single and dual kernels live next to each other and share a driver.
inline bool packageVideoPath(char* package, size_t capacity, Driver driver = Driver::realtime) {
  if (driver == Driver::none) return false;
  const char* to = driver == Driver::launcherGL ? "/driver/TuxLauncherGL.dylib" : "/driver/TuxRealtimeVideo.dylib";
  const size_t bytes = strlen(to) + 1;
  const size_t len = strlen(package);
  const char* suffix = "/kernel/ikernel";
  const char* dual = "/kernel/ikernel-dual";
  if (len > strlen(dual) && !strcmp(package + len - strlen(dual), dual)) suffix = dual;
  if (len <= strlen(suffix)) return false;
  const size_t prefix = len - strlen(suffix);
  if (strcmp(package + prefix, suffix) || prefix + bytes > capacity) return false;
  memcpy(package + prefix, to, bytes);
  return true;
}

inline const char* driverBinding(Driver driver, const char* const* env) {
  if (driver == Driver::none) return nullptr;
  const char* binding = driver == Driver::launcherGL ? kGLBinding : kVideoBinding;
  constexpr size_t prefix = sizeof("DYLD_INSERT_LIBRARIES=") - 1;
  const auto& who = proc::cred();
  if (who.ruid < 501 || who.ruid != who.euid || who.ruid != who.svuid ||
      who.rgid != who.egid || who.rgid != who.svgid || proc::assumed_identity()) return nullptr;
  for (const char* const* p = env; p && *p; ++p) {
    if (!strncmp(*p, "DYLD_INSERT_LIBRARIES=", sizeof("DYLD_INSERT_LIBRARIES=")-1)) return nullptr;
  }
  char resolved[path::kMax], package[path::kMax];
  if (path::resolve(binding + prefix, true, resolved, nullptr, nullptr, true)) return nullptr;
  ssize_t n = readlink("/proc/self/exe", package, sizeof package - 1);
  if (n <= 0 || n >= static_cast<ssize_t>(sizeof package - 1)) return nullptr;
  package[n] = 0;
  if (!packageVideoPath(package, sizeof package, driver)) return nullptr;
  constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
  int file = open(resolved, flags);
  if (file < 0) return nullptr;
  int reference = open(package, flags);
  bool ok = reference >= 0 && matchingDriver(file, reference);
  if (reference >= 0) close(reference);
  close(file);
  return ok ? binding : nullptr;
}
}  // namespace idroid::video
