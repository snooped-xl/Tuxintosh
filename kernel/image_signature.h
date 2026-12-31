// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <sys/stat.h>

namespace idroid::proc {
// Pointer-free, shared alongside the process table entry. A rename can
// replace the entire app while the previous process is still running.
struct ImageSignature {
  uint64_t dev, ino, size, slice;
  int64_t mtime_sec, mtime_nsec;
  uint8_t cdhash[20];
  bool mapped, has_cdhash;
};
void publish_signature(const ImageSignature& image);
bool image_of(int32_t pid, char* path, size_t cap, ImageSignature& image);
}  // namespace idroid::proc

namespace idroid::trap {
void capture_signature(int fd, const struct stat& file, const char* path);
void signatures_before_fork();
void signatures_after_fork();
}  // namespace idroid::trap
