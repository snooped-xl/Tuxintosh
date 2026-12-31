// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstddef>
#include <unistd.h>

namespace idroid::memobj {

// Tuxintosh: Linux maps can be streamed. Preserve independent per-thread
// buffers for nested callers and each parser's existing line/overlap limits.
inline constexpr size_t kMapsBlock = 4u << 10;

// A caught signal between chunks is not the end of the address space.
inline ssize_t read_maps_chunk(int fd, char (&buffer)[kMapsBlock]) {
  ssize_t n;
  do {
    n = read(fd, buffer, sizeof buffer);
  } while (n < 0 && errno == EINTR);
  return n;
}

}  // namespace idroid::memobj
