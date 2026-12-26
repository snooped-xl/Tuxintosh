// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: guest credentials differ from the Linux account owning the volume.
// Return Darwin errors. No truncation or owner changes on an unverified file.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "darwin.h"
#include "path.h"
#include "log.h"

namespace apfelkern::vfs {
namespace d = idroid::darwin;
struct Result { int fd; int error; bool created = false; };

inline int authorize(const char* path, int fd, struct stat st, int required,
                     uint32_t uid, uint32_t gid) {
  if (!uid || !required) return 0;  // Guest root still has to pass Linux open.
  d::apply_guest_mode(st, path, fd);
  auto bits = d::guest_access_bits(st, path, fd, uid, gid);
  return (bits & required) == static_cast<unsigned>(required) ? 0 : d::EACCES_;
}

// Used after openbyid has checked the exact device and inode as well.
inline int existing(const char* path, int fd, const struct stat& st, int flags,
                    uint32_t uid, uint32_t gid) {
  if ((flags & O_PATH) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) return 0;
  if (S_ISDIR(st.st_mode) && (flags & (O_CREAT | O_TRUNC))) return d::EISDIR_;
  const int mode = flags & O_ACCMODE;
  if (mode == O_ACCMODE || (mode == O_RDONLY && (flags & O_TRUNC))) return d::EINVAL_;
  const int need = mode == O_RDWR ? R_OK | W_OK : mode == O_WRONLY ? W_OK : R_OK;
  if (int error = authorize(path, fd, st, need, uid, gid)) return error;
  if ((flags & O_TRUNC) && S_ISREG(st.st_mode) && !idroid::is_log_file(fd, nullptr) &&
      ftruncate(fd, 0) != 0) return d::err(errno);
  return 0;
}

inline Result finish(const char* path, int fd, int flags, mode_t want, bool created,
                     uint32_t uid, uint32_t gid) {
  struct stat st{};
  int error = 0;
  if (fstat(fd, &st)) error = d::err(errno);
  else if (!created) error = existing(path, fd, st, flags, uid, gid);
  else if (idroid::path::is_linux_dev(st.st_dev)) {
    // The caller always creates as the real Linux user, including Mac root.
    if (st.st_uid != geteuid()) error = d::EPERM_;
  }
  else {
    // Preserve the actual creation mask without temporarily changing the
    // process-wide umask. Only the successful exclusive creator sets metadata.
    const mode_t mode = st.st_mode & want & 07777;
    if ((mode & 0600) != 0600) error = d::set_guest_mode(path, fd, mode);
    if (!error) error = d::set_owner(path, fd, uid, gid, true, true);
    // The compatibility helpers can silently ignore unsupported xattrs.
    // Never return a descriptor if the required virtual mode was lost.
    if (!error && fstat(fd, &st)) error = d::err(errno);
    if (!error) {
      d::apply_guest_mode(st, path, fd);
      if ((st.st_mode & 07777) != mode || st.st_uid != uid || st.st_gid != gid)
        error = d::ENOTSUP_;
    }
  }
  if (!error) return {fd, 0, created};
  close(fd);
  return {-1, error};
}

// Apfelkern: after the guest walk, /dev names switch to the Linux device
// tree. Some namespaces expose ptmx through one last, host-only symlink.
// Accept only its two standard spellings. Never follow the supplied target.
inline int open_ptmx_alias(int plain) {
  char target[sizeof "/dev/pts/ptmx"]{};
  ssize_t n = readlink("/dev/ptmx", target, sizeof target);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof target ||
      (strcmp(target, "pts/ptmx") && strcmp(target, "/dev/pts/ptmx"))) {
    errno = ELOOP;
    return -1;
  }
  int dir = open("/dev/pts", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir < 0) return -1;
  struct statfs mount{};
  struct stat st{};
  int fd = -1, error = 0;
  if (fstatfs(dir, &mount)) error = errno;
  else if (mount.f_type != DEVPTS_SUPER_MAGIC) error = ENXIO;
  else if ((fd = openat(dir, "ptmx", plain | O_NOFOLLOW)) < 0) error = errno;
  else if (fstat(fd, &st)) error = errno;
  else if (!S_ISCHR(st.st_mode) || st.st_rdev != makedev(5, 2)) error = ENXIO;
  close(dir);
  if (!error) return fd;
  if (fd >= 0) close(fd);
  errno = error;
  return -1;
}

inline Result open_file(const char* path, int flags, mode_t want, uint32_t uid, uint32_t gid) {
  const bool create = flags & O_CREAT;
  const bool exclusive = create && (flags & O_EXCL);
  if (((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) &&
      d::is_macos_sealed_host_path(path)) return {-1, d::EROFS_};
  if ((flags & O_ACCMODE) == O_ACCMODE || ((flags & O_TRUNC) && (flags & O_ACCMODE) == O_RDONLY) ||
      ((flags & O_PATH) && (flags & (O_CREAT | O_TRUNC)))) return {-1, d::EINVAL_};

  // The guest resolver already followed any permitted final link. Never
  // follow a replacement symlink on the subsequent host operation.
  const int plain = (flags & ~(O_TRUNC | O_CREAT | O_EXCL)) | O_NOFOLLOW;
  if (!exclusive) {
    int fd = open(path, plain);
    if (fd < 0 && errno == ELOOP && !(flags & (O_NOFOLLOW | O_PATH | O_CREAT | O_EXCL | O_TRUNC)) &&
        !strcmp(path, "/dev/ptmx")) fd = open_ptmx_alias(plain);
    if (fd >= 0) return finish(path, fd, flags, want, false, uid, gid);
    if (!create || errno != ENOENT) return {-1, d::err(errno)};
  }

  // Creation needs write and search on the immediate parent, even if the
  // host owner has broader access. Pin that directory for all retry attempts.
  const char* slash = strrchr(path, '/');
  if (!slash || !slash[1]) return {-1, d::EISDIR_};
  char parent[PATH_MAX];
  size_t len = slash == path ? 1 : static_cast<size_t>(slash - path);
  if (len >= sizeof parent) return {-1, d::ENAMETOOLONG_};
  memcpy(parent, path, len);
  parent[len] = 0;
  int dir = open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir < 0) return {-1, d::err(errno)};
  struct stat st{};
  int error = fstat(dir, &st) ? d::err(errno) : authorize(parent, dir, st, W_OK | X_OK, uid, gid);
  if (error) { close(dir); return {-1, error}; }
  int fd = -1;
  bool created = false;
  for (int n = 0; n < 4; ++n) {
    fd = openat(dir, slash + 1, plain | O_CREAT | O_EXCL, idroid::path::in_linux(path) ? (want & 0777) : (want & 07777) | 0600);
    if (fd >= 0) { created = true; break; }
    if (errno != EEXIST || exclusive) { error = d::err(errno); break; }
    fd = openat(dir, slash + 1, plain);
    if (fd >= 0) break;
    if (errno != ENOENT) { error = d::err(errno); break; }
  }
  close(dir);
  if (fd < 0) return {-1, error ? error : d::EAGAIN_};
  return finish(path, fd, flags, want, created, uid, gid);
}

// Apfelkern: pathname truncate must enforce the same write permissions as
// O_TRUNC. Pin the regular inode before opening it for writing, so devices and
// FIFOs are never opened for I/O. The guest resolver already followed links.
inline int truncate_file(const char* path, off_t length, uint32_t uid, uint32_t gid) {
  if (d::is_macos_sealed_host_path(path)) return d::EROFS_;
  if (length < 0) return d::EINVAL_;
  int held = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (held < 0) return d::err(errno);
  struct stat identity{};
  int error = 0;
  if (fstat(held, &identity)) error = d::err(errno);
  else if (S_ISDIR(identity.st_mode)) error = d::EISDIR_;
  else if (S_ISLNK(identity.st_mode)) error = d::ELOOP_;
  else if (!S_ISREG(identity.st_mode)) error = d::EINVAL_;
  else if (d::is_macos_sealed_fd(held)) error = d::EROFS_;
  if (error) { close(held); return error; }

  // O_PATH itself cannot answer fgetxattr. Reopen the pinned file, keeping
  // the host's ordinary write and read-only mount checks in effect.
  char proc[64];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", held);
  int fd = open(proc, O_WRONLY | O_CLOEXEC);
  if (fd < 0) error = d::err(errno);
  close(held);
  if (error) return error;
  struct stat st{};
  if (fstat(fd, &st)) error = d::err(errno);
  else if (st.st_dev != identity.st_dev || st.st_ino != identity.st_ino) error = d::EAGAIN_;
  else if (int e = authorize(path, fd, st, W_OK, uid, gid)) error = e;
  else if (!idroid::is_log_file(fd, nullptr) && ftruncate(fd, length)) error = d::err(errno);
  close(fd);
  return error;
}
}  // namespace apfelkern::vfs
