// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: Darwin evaluates file actions in order. A directory action affects
// later relative OPENs and the lookup of the executable itself. Validate that
// sequence before returning a PID, without chdir or opening a file in the caller.
#include "darwin.h"
#include "intel_activation.h"
#include "path.h"
#include "trap.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace idroid::proc::spawn_cwd {
namespace d = idroid::darwin;

// Darwin LP64 psfa_action. Bytes after the first two words are a tagged union.
struct Action {
  int32_t type, fd;
  unsigned char data[1032];
  int argument() const {
    int n;
    memcpy(&n, data, sizeof n);
    return n;
  }
  const char* path_arg() const { return reinterpret_cast<const char*>(data + (type == 0 ? 6 : 0)); }
};
static_assert(sizeof(Action) == 1040);

// A directory descriptor may have been opened through a symlink or renamed.
// Map the current directory back through the guest's own mounts. Never treat a
// host pathname that could not be mapped as a guest path.
inline int from_fd(int fd, char* guest) {
  if (fd < 0 || apfelkern::activation::internal(fd)) return d::EBADF_;
  struct stat st;
  if (fstat(fd, &st)) return d::err(errno);
  if (!S_ISDIR(st.st_mode)) return d::ENOTDIR_;
  char link[64], host[path::kMax];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(link, host, sizeof host);
  if (n < 0) return d::err(errno);
  if (static_cast<size_t>(n) == sizeof host) return d::ENAMETOOLONG_;
  host[n] = 0;
  if (!path::to_guest(host, guest)) return d::EBADF_;
  if (int e = path::resolve(guest, true, host)) return e;
  struct stat current;
  if (stat(host, &current) || current.st_dev != st.st_dev || current.st_ino != st.st_ino)
    return d::ENOENT_;
  return 0;
}

struct Changes {
  struct Entry { int index; std::string dir; };
  std::vector<Entry> entries;
  const char* before(int index) const {
    for (auto i = entries.rbegin(); i != entries.rend(); ++i)
      if (i->index < index) return i->dir.c_str();
    return nullptr;
  }
  // Walk back through the actions producing this descriptor. If an OPEN
  // produced it, resolve the name in the directory in effect at the OPEN.
  int resolve_dir(const Action* actions, int index, char* guest) const {
    int source = index;
    if (actions[index].type == 6) {  // FCHDIR
      int fd = actions[index].fd;
      if (fd < 0 || apfelkern::activation::internal(fd)) return d::EBADF_;
      for (int j = index - 1; j >= 0; --j) {
        auto& a = actions[j];
        if (a.type == 2 && a.argument() == fd) {
          fd = a.fd;
          if (fd < 0 || apfelkern::activation::internal(fd)) return d::EBADF_;
        } else if (a.fd == fd && a.type == 1) return d::EBADF_;
        else if (a.fd == fd && a.type == 0) { source = j; break; }
      }
      if (source == index) return from_fd(fd, guest);
    }
    auto& a = actions[source];
    int flags = a.type == 0 ? a.argument() : 0;
    bool follow = !(flags & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
    char host[path::kMax];
    if (int e = path::resolve(a.path_arg(), follow, host, guest, before(source),
                              flags & d::O_NOFOLLOW_ANY_)) return e;
    struct stat st;
    if (lstat(host, &st)) return d::err(errno);
    if (S_ISLNK(st.st_mode) && (flags & d::O_NOFOLLOW_)) return d::ELOOP_;
    if (!S_ISDIR(st.st_mode)) return d::ENOTDIR_;
    if ((flags & d::O_CREAT_) && (flags & d::O_EXCL_)) return d::EEXIST_;
    if (flags & (d::O_ACCMODE_ | d::O_TRUNC_ | d::O_CREAT_)) return d::EISDIR_;
    return 0;
  }
};

struct Plan {
  std::unique_ptr<Action[]> actions;
  int32_t count = 0;
  Changes changes;
  const char* base() const { return changes.before(count); }
  int prepare(uint64_t addr, uint64_t size) {
    if (!addr) return 0;
    if (size < 8) return d::EINVAL_;
    if (!trap::copy_in(&count, addr + 4, sizeof count)) return d::EFAULT_;
    if (count < 0 || count > 1024 || static_cast<uint64_t>(count) > (size - 8) / sizeof(Action))
      return d::EINVAL_;
    if (!count) return 0;
    // Use the same bounded snapshot for preflight and for the actual child.
    actions.reset(new (std::nothrow) Action[count]);
    if (!actions) return d::ENOMEM_;
    if (!trap::copy_in(actions.get(), addr + 8, count * sizeof(Action))) return d::EFAULT_;
    for (int i = 0; i < count; ++i) {
      const auto& action = actions[i];
      if ((action.type == 0 || action.type == 5) && !memchr(action.path_arg(), 0, 1024))
        return d::ENAMETOOLONG_;
      if (action.type != 5 && action.type != 6) continue;
      char next[path::kMax];
      if (int e = changes.resolve_dir(actions.get(), i, next)) return e;
      changes.entries.push_back({i, next});
    }
    return 0;
  }
  void release() {
    actions.reset();
    std::vector<Changes::Entry>().swap(changes.entries);
  }
};
}  // namespace idroid::proc::spawn_cwd
