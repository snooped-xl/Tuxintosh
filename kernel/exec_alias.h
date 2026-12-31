// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdio>
#include <cstring>

// Tuxintosh: host-managed executable aliases. Each manifest line is
// "source<TAB>replacement". The resolver validates the replacement in the
// guest root, so any compatibility app can be declared without kernel changes.
namespace tuxintosh::exec_alias {
template <class Resolve>
bool match(const char* manifest, size_t length, const char* path, char* out, size_t capacity,
           Resolve&& resolve) {
  if (!manifest || !path || !out || !capacity) return false;
  const char* const end = manifest + length;
  for (const char* line = manifest; line < end;) {
    const char* nl = static_cast<const char*>(std::memchr(line, '\n', size_t(end - line)));
    const char* stop = nl ? nl : end;
    if (stop > line && stop[-1] == '\r') --stop;
    const char* tab = static_cast<const char*>(std::memchr(line, '\t', size_t(stop - line)));
    if (tab) {
      const size_t src_len = size_t(tab - line);
      const size_t dst_len = size_t(stop - tab - 1);
      if (src_len == std::strlen(path) && !std::memcmp(line, path, src_len) && dst_len > 0 &&
          dst_len < capacity && dst_len < 1024 &&
          !std::memchr(tab + 1, '\0', dst_len)) {
        char target[1024];
        std::memcpy(target, tab + 1, dst_len);
        target[dst_len] = '\0';
        if (resolve(target, out, capacity)) return true;
      }
    }
    line = nl ? nl + 1 : end;
  }
  return false;
}
}  // namespace tuxintosh::exec_alias
