// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::loader {
// Versioned launch packages may carry their own login helper. Only the
// project executable is eligible. Unbundled installs keep the guest copy.
inline int open_session_image(const char* guest, const char* original, bool dual,
                              bool nonblocking = false) {
  if (std::strcmp(guest, "/Library/Application Support/Apfelkern/loginwindow") == 0) {
    char path[4096];
    const char* sibling = dual ? "/loginwindow-dual" : "/loginwindow-single";
    const size_t bytes = std::strlen(sibling) + 1;
    const ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n > 0 && size_t(n) < sizeof path - 1) {
      path[n] = 0;
      char* slash = std::strrchr(path, '/');
      if (slash && size_t(slash - path) <= sizeof path - bytes) {
        std::memcpy(slash, sibling, bytes);
        const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
          struct stat st{};
          if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              (st.st_uid == geteuid() || st.st_uid == 0) && !(st.st_mode & 0022))
            return fd;
          close(fd);
        }
      }
    }
  }
  return open(original, O_RDONLY | O_CLOEXEC | (nonblocking ? O_NONBLOCK : 0));
}
}  // namespace idroid::loader
