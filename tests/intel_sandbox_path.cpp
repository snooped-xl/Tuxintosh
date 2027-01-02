// SPDX-License-Identifier: GPL-3.0-or-later
// Host-only regression for App Sandbox container path confinement.
// c++ -std=c++20 -O2 tests/intel_sandbox_path.cpp -o build/host/intel-sandbox-path
#include "../kernel/sandbox_path.h"

#include <cassert>
#include <cstdio>

namespace sb = idroid::sandbox;

int main() {
  static constexpr const char* container =
      "/Users/darwin/Library/Containers/ru.keepcoder.Telegram.ImageDecode/Data";

  // Unsandboxed processes, sandboxes without a container, and non-user-container
  // sandboxes (such as the iOS application container layout) keep existing access.
  assert(sb::allows(false, container, "/Users/darwin"));
  assert(sb::allows(false, container, "/Users/darwin/.CFUserTextEncoding"));
  assert(sb::allows(true, "", "/Users/darwin"));
  assert(sb::allows(true, nullptr, "/Users/darwin"));
  assert(sb::allows(true, "/private/var/mobile/Containers/Data/Application/abc/Data",
                   "/private/var/mobile/Containers/Data/Application/abc/Data/file"));

  // A containerized sandbox can open its own container and system paths, but not the
  // user's real home, hidden files, Desktop, or another container.
  assert(sb::allows(true, container, container));
  assert(sb::allows(true, container, "/Users/darwin/Library/Containers/ru.keepcoder.Telegram.ImageDecode/Data/file"));
  assert(sb::allows(true, container, "/Users/darwin/Library/Containers/ru.keepcoder.Telegram.ImageDecode/Data/file", true));
  assert(sb::allows(true, container, "/Applications/Telegram.app/Contents/MacOS/Telegram"));
  assert(sb::allows(true, container, "/System/Library/Frameworks/Security.framework"));
  assert(sb::allows(true, container, "/Users/darwin2/file"));
  assert(!sb::allows(true, container, "/Users/darwin"));
  assert(!sb::allows(true, container, "/Users/darwin/"));
  assert(!sb::allows(true, container, "/Users/darwin/Desktop"));
  assert(!sb::allows(true, container, "/Users/darwin/.zshrc"));
  assert(!sb::allows(true, container, "/Users/darwin/Library"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/Containers"));
  assert(!sb::allows(true, container,
                      "/Users/darwin/Library/Containers/ru.keepcoder.Telegram/Data/file"));
  assert(!sb::allows(true, container,
                      "/Users/darwin/Library/Containers/ru.keepcoder.Telegram.ImageDecode"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/ContainersX/file"));

  // macOS application.sb shares a small set of real-home resources with every sandboxed
  // process. They stay readable; only the documented writable ones accept writes.
  assert(sb::allows(true, container, "/Users/darwin/.CFUserTextEncoding"));
  assert(!sb::allows(true, container, "/Users/darwin/.CFUserTextEncoding", true));
  assert(sb::allows(true, container, "/Users/darwin/Library/Fonts/Helvetica.ttc"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/Fonts/Helvetica.ttc", true));
  assert(sb::allows(true, container, "/Users/darwin/Library/Keychains/login.keychain-db"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/Keychains/login.keychain-db", true));
  assert(sb::allows(true, container,
                    "/Users/darwin/Library/Preferences/com.apple.security.plist"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/Preferences/other.plist"));
  assert(!sb::allows(true, container, "/Users/darwin/Library/FontsExtra/Helvetica.ttc"));
  assert(sb::allows(true, container, "/Users/darwin/Library/Colors/AccentColor.colorset", true));
  assert(sb::allows(true, container, "/Users/darwin/.Trash/file", true));

  // /private and /Users spellings agree on both sides.
  assert(!sb::allows(true, container, "/private/Users/darwin"));
  assert(sb::allows(true, container,
                    "/private/Users/darwin/Library/Containers/ru.keepcoder.Telegram.ImageDecode/Data/file"));
  static constexpr const char* private_container =
      "/private/Users/darwin/Library/Containers/test.container/Data";
  assert(!sb::allows(true, private_container, "/Users/darwin"));
  assert(sb::allows(true, private_container, "/Users/darwin/Library/Containers/test.container/Data/file"));
  assert(sb::allows(true, private_container, "/private/Users/darwin/Library/Containers/test.container/Data/file"));

  puts("PASS sandbox container path confinement and controls");
  return 0;
}
