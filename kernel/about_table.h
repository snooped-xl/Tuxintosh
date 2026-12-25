// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: Intel AppleSystemInfo has neither a PC family nor an AMD CPU
// entry. Only the About extension can read this optional display resource.
// Keep the original bundle sealed, including its normal write protections.
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "path.h"

namespace apfelkern::about {
inline constexpr char program[] =
    "/System/Library/ExtensionKit/Extensions/AboutExtension.appex/Contents/MacOS/AboutExtension";
inline constexpr char resource[] =
    "/System/Library/PrivateFrameworks/AppleSystemInfo.framework/Versions/A/Resources/AppleSystemInfo.loctable";

inline int table(const char* exe, const char* host, int flags, struct stat* display = nullptr) {
  using namespace idroid;
  if (strcmp(exe, program) || (flags & (O_ACCMODE | O_CREAT | O_TRUNC | O_APPEND)) != O_RDONLY ||
      strncmp(host, path::root(), path::root_len()) || strcmp(host + path::root_len(), resource))
    return -1;

  // The launcher supplies one regular file next to the boot's shared memory
  // directory. Never interpret a guest-selected path as a host file name.
  const char* dir = path::shm_dir();
  const char* leaf = strrchr(dir, '/');
  if (!leaf || strcmp(leaf, "/.ikernel-shm")) return -1;
  char name[path::kMax];
  int n = snprintf(name, sizeof name, "%.*s/apfelkern-about.loctable", int(leaf - dir), dir);
  if (n < 0 || n >= static_cast<int>(sizeof name)) return -1;
  int fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st;
  char header[8];
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 0222) ||
      st.st_size < 40 || st.st_size > 131072 || pread(fd, header, sizeof header, 0) != 8 ||
      memcmp(header, "bplist00", 8)) {
    close(fd);
    return -1;
  }
  if (display) display->st_size = st.st_size;
  return fd;
}
}  // namespace apfelkern::about
