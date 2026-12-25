// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "shm.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <cstdint>

namespace idroid::memobj::snapshot {

// Apfelkern: count newly created private snapshots, not mappings, views or
// sparsely allocated writable regions. Saturate rather than wrap at large sizes.
constexpr uint64_t kBudget = 24ull << 20;
struct Pressure {
  uint64_t bytes;
  int cursor;
  void charge(uint64_t len) {
    bytes = len >= kBudget - bytes ? kBudget : bytes + len;
  }
  bool due() const { return bytes >= kBudget; }
};

// Apfelkern: guest exec stays in the same Linux process. O_CLOEXEC alone
// does not release a copy of another thread's transient backing descriptor.
// Freeze only opens/closes across fork, not I/O, mapping or the table scan.
// VMA references survive independently of the descriptor in both processes.
inline shm::Lock files_lock;
inline int files[4096];
inline unsigned nfiles = 0;
inline int open_backing(const char* name, int flags, mode_t mode = 0) {
  shm::Hold hold(files_lock);
  if (nfiles == sizeof(files) / sizeof(files[0])) {
    errno = EMFILE;
    return -1;
  }
  const int fd = open(name, flags | O_CLOEXEC, mode);
  if (fd >= 0) files[nfiles++] = fd;
  return fd;
}
inline int close_backing(int fd) {
  shm::Hold hold(files_lock);
  for (unsigned i = nfiles; i; --i) {
    if (files[i - 1] != fd) continue;
    files[i - 1] = files[--nfiles];
    return close(fd);
  }
  errno = EBADF;
  return -1;
}
inline void before_fork() { files_lock.lock(); }
inline void after_fork(bool child) {
  if (child) {
    while (nfiles) close(files[--nfiles]);
  }
  files_lock.unlock();
}

// Keep the old inodes open until the table lock has been released. The
// last close can free many pages. Bound both work and temporary descriptors.
struct Retired {
  int fd[16];
  unsigned count = 0;
  uint64_t bytes = 0;
  bool full() const { return count == 16 || bytes >= 2 * kBudget; }
  void append(int file, uint64_t len) {
    fd[count++] = file;
    bytes += len;
  }
  void finish() {
    while (count) close_backing(fd[--count]);
  }
};

// On these local Linux filesystems a file-backed VMA holds a reference to
// its open file description. A shared flock survives closing the descriptor,
// splitting the mapping and inheriting it via fork. New opens must also pin
// before mmap. Any unsupported path falls back to the existing maps scan.
inline bool local(int fd) {
  struct statfs fs{};
  if (fstatfs(fd, &fs) != 0) return false;
  switch (static_cast<uint32_t>(fs.f_type)) {
    case 0x01021994:  // tmpfs
    case 0xef53:      // ext
    case 0x58465342:  // XFS
    case 0x9123683e:  // Btrfs
      return true;
    default:
      return false;
  }
}
inline bool pin(int fd) {
  return fd >= 0 && flock(fd, LOCK_SH | LOCK_NB) == 0;
}
inline int try_unused(const char* path) {
  const int fd = open_backing(path, O_RDONLY | O_NOFOLLOW);
  if (fd < 0) return -1;
  if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
  close_backing(fd);
  return -1;
}
}  // namespace idroid::memobj::snapshot
