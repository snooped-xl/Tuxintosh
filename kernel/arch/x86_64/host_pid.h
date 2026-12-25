// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: bind a guest process to its original Linux process, even when
// waitpid has already released its number. Linux's 64-bit pidfs associates
// the inode with struct pid, not with a particular open file description.
// Filesystem constants from Linux uapi/linux/magic.h, P_PIDFD from linux/wait.h.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace apfelkern::host_pid {
struct Identity {
  uint64_t device, inode;
  int error;
};
enum class Mode { Verified, Anonymous, Legacy };
// Set once by init_first, inherited across host forks and in-place guest exec.
inline Mode mode = Mode::Verified;
constexpr uint32_t pidfs = 0x50494446, anonfs = 0x09041934;
constexpr int pidfd_wait = 3;

// No pidfd remains open between operations. An in-place guest exec does not
// close host CLOEXEC descriptors, so exclude fork from the transient interval.
// Like vm::fork_with_map_lock, each private copy clears its own guard.
inline std::atomic_flag gate = ATOMIC_FLAG_INIT;
struct Guard {
  Guard() { while (gate.test_and_set(std::memory_order_acquire)) sched_yield(); }
  ~Guard() { gate.clear(std::memory_order_release); }
  Guard(const Guard&) = delete;
  Guard& operator=(const Guard&) = delete;
};

class Handle {
 public:
  explicit Handle(pid_t pid) {
    do fd = static_cast<int>(syscall(SYS_pidfd_open, pid, 0u)); while (fd < 0 && errno == EINTR);
  }
  ~Handle() { if (fd >= 0) close(fd); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  int fd;

  int inspect(Identity& id, bool probe) const {
    struct statfs fs{};
    struct stat st{};
    if (fstatfs(fd, &fs) != 0) return errno;
    const auto type = static_cast<uint32_t>(fs.f_type);
    if (probe && type == anonfs) mode = Mode::Anonymous;
    if (mode == Mode::Anonymous) return type == anonfs ? 0 : ESRCH;
    if (type != pidfs) return ESRCH;
    if (fstat(fd, &st) != 0) return errno;
    if (!st.st_ino) return ESRCH;
    id.device = st.st_dev;
    id.inode = st.st_ino;
    return 0;
  }
};

inline Identity bind(const Guard&, pid_t pid, bool parent, bool probe = false) {
  if (pid <= 0) return {0, 0, ESRCH};
  if (mode == Mode::Legacy) return {};
  Handle file(pid);
  if (file.fd < 0) {
    const int error = errno;
    // Only the initial self probe can opt out. Resource or policy failures
    // and missing processes never downgrade a verified boot.
    if (probe && error == ENOSYS) {
      mode = Mode::Legacy;
      return {};
    }
    return {0, 0, error};
  }
  Identity id{};
  id.error = file.inspect(id, probe);
  if (!id.error && parent && mode == Mode::Verified) {
    // A competing waiter may have reaped an early child before publication.
    // Establish that this particular handle still denotes our own child.
    siginfo_t info{};
    long result;
    do result = syscall(SYS_waitid, pidfd_wait, file.fd, &info, WEXITED | WNOHANG | WNOWAIT, nullptr);
    while (result < 0 && errno == EINTR);
    if (result < 0) id.error = errno == ECHILD ? ESRCH : errno;
  }
  return id;
}

inline Identity record(pid_t pid, bool parent, bool probe = false) {
  Guard guard;
  return bind(guard, pid, parent, probe);
}

// Apfelkern: final shutdown uses a stricter interface. Validate the
// recorded process, verify it is *our* living child and address it on
// one handle. Never fall back to kill(2), even on an older host.
inline int end_child(pid_t pid, const Identity& expected, int signal) {
  if (mode != Mode::Verified || expected.error || !expected.inode) return EINVAL;
  if (pid <= 1 || pid == getpid()) return ESRCH;
  if (signal != SIGTERM && signal != SIGKILL) return EINVAL;
  Guard guard;
  Handle file(pid);
  if (file.fd < 0) return errno;
  Identity current{};
  if (int e = file.inspect(current, false)) return e;
  if (current.inode != expected.inode || current.device != expected.device) return ESRCH;
  siginfo_t info{};
  long result;
  do result = syscall(SYS_waitid, pidfd_wait, file.fd, &info, WEXITED | WNOHANG | WNOWAIT, nullptr);
  while (result < 0 && errno == EINTR);
  if (result < 0) return errno;
  if (info.si_pid) return ESRCH;
  return syscall(SYS_pidfd_send_signal, file.fd, signal, nullptr, 0u) < 0 ? errno : 0;
}

// Return a Linux errno. The actual send uses the very handle just checked.
// Self cannot be recycled while executing here and needs no spare descriptor.
inline int send(pid_t pid, const Identity& expected, int signal, bool own) {
  if (pid <= 0) return ESRCH;
  if (own) {
    if (pid != getpid()) return ESRCH;
    return ::kill(getpid(), signal) < 0 ? errno : 0;
  }
  if (expected.error) return expected.error;
  if (mode == Mode::Legacy) return ::kill(pid, signal) < 0 ? errno : 0;
  Guard guard;
  Handle file(pid);
  if (file.fd < 0) return errno;
  Identity current{};
  if (int error = file.inspect(current, false)) return error;
  if (mode == Mode::Verified &&
      (!expected.inode || current.inode != expected.inode || current.device != expected.device))
    return ESRCH;
  return syscall(SYS_pidfd_send_signal, file.fd, signal, nullptr, 0u) < 0 ? errno : 0;
}
}  // namespace apfelkern::host_pid
