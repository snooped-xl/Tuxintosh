// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: macOS login needs the system utmpx database to register a TTY.
// There is no general set-ID transition here. Scope the accounting operation
// to a measured, sealed login image and the original database of this boot.
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <cstdlib>
#include <cerrno>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cstdint>
#include <cstring>

#include "darwin.h"
#include "log.h"
#include "path.h"
#include "shm.h"

namespace idroid::trap {
bool measured_login(int fd);
}
namespace apfelkern::accounting {
namespace p = idroid::path;
namespace d = idroid::darwin;
constexpr char file[] = "/private/var/run/utmpx";
constexpr char program[] = "/usr/bin/login";

struct Identity {
  dev_t dev;
  ino_t ino;
  int64_t seconds;
  uint32_t nanoseconds;
};
struct Binding {
  idroid::shm::Lock lock;
  Identity boot_file;
  bool bound;
};
inline Binding* binding = nullptr;
inline pid_t owner = -1;
inline int32_t guest = -1;
inline Identity issued{};
inline bool has_ledger = false;

inline bool at(const char* host, const char* suffix) {
  size_t n = p::root_len();
  return n && host && !strncmp(host, p::root(), n) &&
         !strcmp(host + n, suffix) && !p::in_share(host);
}

// Root creates a fresh accounting database during startup. Narrow only
// its creation request, independent of the launching desktop's umask.
// The normal VFS path never changes permissions on an existing object.
inline mode_t creation_mode(const char* host, int flags, mode_t requested, uint32_t uid) {
  if (binding && uid == 0 && (flags & O_CREAT) && at(host, file)) return requested & 0600;
  return requested;
}

// Resolve both fixed names from the guest root, without symlink traversal.
// An unsupported host or ambiguous inode identity leaves normal permissions.
inline int fixed_open(const char* suffix, int flags) {
  int dir = open(p::root(), O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
  if (dir < 0) return -1;
  struct open_how how{};
  how.flags = flags | O_NOFOLLOW | O_CLOEXEC;
  how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
  int fd = static_cast<int>(syscall(SYS_openat2, dir, suffix + 1, &how, sizeof how));
  close(dir);
  return fd;
}

inline bool identify(int fd, Identity& id) {
  struct stat st{};
  struct statx extra{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
      st.st_uid != getuid() || (st.st_mode & 07777) != 0600 ||
      syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_BTIME, &extra) ||
      !(extra.stx_mask & STATX_BTIME)) return false;
  d::apply_guest_mode(st, nullptr, fd);
  if (st.st_uid || st.st_gid || (st.st_mode & 07777) != 0600) return false;
  id = {st.st_dev, st.st_ino, extra.stx_btime.tv_sec, extra.stx_btime.tv_nsec};
  return true;
}

// Retain the original accounting inode, or the new one if the guest
// replaces its database during startup. Only the exclusive creator running
// with guest root credentials can establish the new identity.
inline void remember(const char* host, int fd) {
  if (!binding || !at(host, file)) return;
  Identity now{};
  if (!identify(fd, now)) return;
  idroid::shm::Hold hold(binding->lock);
  binding->boot_file = now;
  binding->bound = true;
  ILOG(kPath, "accounting: bound newly verified database");
}

inline void init() {
  if (!d::g_macos_ssv) return;
  binding = idroid::shm::make<Binding>();
  char host[p::kMax];
  if (p::resolve(file, true, host) || !at(host, file)) return;
  int fd = fixed_open(file, O_RDONLY | O_NONBLOCK);
  if (fd < 0) return;
  remember(host, fd);
  close(fd);
}

inline bool image(int fd, const char* name, const char* host) {
  if (!binding || strcmp(name, program) || !at(host, program) ||
      !d::is_macos_sealed_host_path(host)) return false;
  struct stat a{}, b{};
  int check = fixed_open(program, O_PATH);
  if (check < 0) return false;
  bool ok = !fstat(fd, &a) && !fstat(check, &b) && S_ISREG(a.st_mode) &&
            a.st_nlink == 1 && !(a.st_mode & 0222) &&
            a.st_dev == b.st_dev && a.st_ino == b.st_ino && idroid::trap::measured_login(fd);
  close(check);
  ILOG(kPath, "accounting: measured image=%d", ok);
  return ok;
}

// Revocation is independent of the guest descriptor flags. A dup, a
// cleared FD_CLOEXEC or a high-numbered alias must not reach a child or a
// replacement program. This scan runs only when leaving an authorized login.
inline void drop_alias(int fd) {
  struct stat st{};
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
      st.st_dev == issued.dev && st.st_ino == issued.ino) close(fd);
}

inline void reset() {
  owner = guest = -1;
  if (!has_ledger) return;
  bool done = false;
  if (DIR* directory = opendir("/proc/self/fd")) {
    for (;;) {
      errno = 0;
      auto* entry = readdir(directory);
      if (!entry) { done = errno == 0; break; }
      char* end = nullptr;
      long fd = strtol(entry->d_name, &end, 10);
      if (end != entry->d_name && !*end && fd >= 0 && fd <= INT32_MAX)
        drop_alias(static_cast<int>(fd));
    }
    closedir(directory);
  }
  if (!done) {
    // No free descriptor or a missing procfs. Linux limits fd indices by
    // nr_open. Use the host ceiling that this runtime sets at startup.
    struct rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) || limit.rlim_max > INT32_MAX) _exit(126);
    for (rlim_t n = 0; n < limit.rlim_max; ++n) drop_alias(static_cast<int>(n));
  }
  issued = {};
  has_ledger = false;
}

// Darwin's on-disk utmpx32 signature. Reject unrelated files even if they
// have protected metadata. Read only the public header, never login records.
inline bool signature(int fd) {
  constexpr char version[] = "utmpx-1.00";
  struct stat st{};
  char prefix[sizeof version];
  uint16_t type = 0;
  return !fstat(fd, &st) && st.st_size >= 628 && st.st_size % 628 == 0 &&
         pread(fd, prefix, sizeof prefix, 0) == sizeof prefix && !memcmp(prefix, version, sizeof version) &&
         pread(fd, &type, sizeof type, 296) == sizeof type && type == 10;
}

inline void enter(bool verified, int32_t pid, char* const* env) {
  if (!verified || !isatty(STDIN_FILENO)) return;
  for (; env && *env; ++env) {
    const char* eq = strchr(*env, '=');
    const char* loader = strstr(*env, "DYLD_");
    if (!eq || (loader && loader < eq) || !strncmp(*env, "LD_", 3)) return;
  }
  guest = pid;
  owner = getpid();
  ILOG(kPath, "accounting: tty login active pid=%d", pid);
}

inline int open_ledger(const char* host, int flags, int32_t pid, uint32_t uid, uint32_t euid) {
  if (owner < 0 || !binding || uid != 501 || uid != euid || guest != pid || owner != getpid() ||
      (flags & ~O_CLOEXEC) != O_RDWR || !at(host, file) || !isatty(STDIN_FILENO)) return -1;
  int fd = fixed_open(file, O_RDWR | O_NONBLOCK);
  if (fd < 0) return -1;
  Identity now{};
  idroid::shm::Hold hold(binding->lock);
  const auto& boot_file = binding->boot_file;
  if (fd < 900 && identify(fd, now) && binding->bound && signature(fd) &&
      (!has_ledger || (issued.dev == now.dev && issued.ino == now.ino)) &&
      boot_file.dev == now.dev && boot_file.ino == now.ino &&
      boot_file.seconds == now.seconds && boot_file.nanoseconds == now.nanoseconds &&
      fcntl(fd, F_SETFL, 0) == 0) {
    issued = now;
    has_ledger = true;
    ILOG(kPath, "accounting: matched tty database pid=%d", pid);
    return fd;
  }
  ILOG(kPath, "accounting: database mismatch bound=%d same=%d", binding->bound, boot_file.ino == now.ino);
  close(fd);
  return -1;
}
}  // namespace apfelkern::accounting
