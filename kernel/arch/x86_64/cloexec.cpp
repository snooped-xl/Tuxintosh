// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the descriptors that the guest marked close-on-exec.
#include "cloexec.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <cstdint>

namespace apfelkern::cloexec {
namespace {
// The guest's descriptors are the low numbers: the kernel keeps its own long-lived ones from
// 900 up (log.h, kevent.cpp, fileport_makeport).
constexpr int kMax = 900;
struct Mark {
  bool on;
  uint64_t dev, ino;
};
// Per process: a fork copies it, as the child's descriptors are the parent's.
Mark g_marks[kMax];
}  // namespace

void note(int fd, bool on) {
  if (fd < 0 || fd >= kMax) return;
  struct stat st;
  if (!on || fstat(fd, &st) != 0) {
    g_marks[fd].on = false;
    return;
  }
  g_marks[fd] = {true, static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)};
}

int take(int* out, int cap) {
  int n = 0;
  for (int fd = 0; fd < kMax; ++fd) {
    if (!g_marks[fd].on) continue;
    g_marks[fd].on = false;
    struct stat st;
    const int flags = fcntl(fd, F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC) || fstat(fd, &st) != 0) continue;
    if (static_cast<uint64_t>(st.st_dev) != g_marks[fd].dev || static_cast<uint64_t>(st.st_ino) != g_marks[fd].ino)
      continue;
    if (n < cap) out[n++] = fd;
  }
  return n;
}
}  // namespace apfelkern::cloexec
