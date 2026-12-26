// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string_view>

namespace idroid::proc::exit_trace {
// Only top-level bundle executables. Never emit a dynamic path or command name.
enum Role : uint8_t { None, Finder, TextEdit, Terminal, Regular, DirtyA, DirtyB, DirtyProof };
inline Role classify(std::string_view path) {
  if (path == "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder") return Finder;
  if (path == "/System/Applications/TextEdit.app/Contents/MacOS/TextEdit") return TextEdit;
  if (path == "/System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal") return Terminal;
  if (path == "/Applications/DirtyA.app/Contents/MacOS/DirtyA") return DirtyA;
  if (path == "/Applications/DirtyB.app/Contents/MacOS/DirtyB") return DirtyB;
  if (path == "/Applications/DirtyProof.app/Contents/MacOS/DirtyProof") return DirtyProof;
  constexpr std::string_view system("/System/Applications/"), local("/Applications/");
  if (path.starts_with(system)) path.remove_prefix(system.size());
  else if (path.starts_with(local)) path.remove_prefix(local.size());
  else return None;
  constexpr std::string_view utils("Utilities/");
  if (path.starts_with(utils)) path.remove_prefix(utils.size());
  const auto sep = path.find('/');
  if (sep == std::string_view::npos || sep <= 4 || !path.substr(0, sep).ends_with(".app")) return None;
  path.remove_prefix(sep);
  constexpr std::string_view macos("/Contents/MacOS/");
  if (!path.starts_with(macos)) return None;
  path.remove_prefix(macos.size());
  if (path.empty() || path == "." || path == ".." || path.find('/') != std::string_view::npos) return None;
  return Regular;
}
}  // namespace idroid::proc::exit_trace
