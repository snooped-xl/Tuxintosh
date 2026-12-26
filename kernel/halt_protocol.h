// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: the host owns this boot's private directory and pins both the
// opt-in and request inodes. Only fixed leaf names ever reach a filesystem call.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace apfelkern::halt {
constexpr char session[] = "/Library/Application Support/Apfelkern/loginwindow";
enum State { Legacy, Idle, Requested, Pending, Cancelling, Cancelled, Confirmed };
enum Action { Inspect, Ready, Claim, Confirm, Cancel };

struct File {
  int fd;
  ~File() { if (fd >= 0) close(fd); }
};

inline bool same(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

inline bool marker(const struct stat& s) {
  return S_ISREG(s.st_mode) && (s.st_mode & 07777) == 0600 && s.st_uid == getuid() &&
         s.st_nlink == 1 && s.st_size == 0;
}

// mtime survives rename. The host's open descriptor prevents inode reuse
// throughout the request. A pinned fd also spans each individual transition.
inline bool matches(const struct stat& s, const struct stat& token) {
  return marker(s) && same(s, token) && s.st_mtim.tv_sec == token.st_mtim.tv_sec &&
         s.st_mtim.tv_nsec == token.st_mtim.tv_nsec;
}

inline bool visible(const char* dir, const char* root) {
  if (!root || !*root) return false;
  size_t n = strlen(root);
  return !strncmp(dir, root, n) && (n == 1 || dir[n] == '/' || !dir[n]);
}

class Protocol {
 public:
  // Called once before the first guest process. A bad opt-in is sticky:
  // removing or replacing it later cannot enable the legacy path.
  void boot(const char* scratch, const char* root, const char* share) {
    if (!scratch) return;
    if (!realpath(scratch, path_)) { enabled_ = true; return; }
    File d{open(path_, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY)};
    if (d.fd >= 0 && fstatat(d.fd, "host-interactive", &opt_, AT_SYMLINK_NOFOLLOW) &&
        errno == ENOENT) return;
    enabled_ = true;
    if (d.fd < 0 || !marker(opt_) || strcmp(path_, scratch) || !strcmp(path_, "/") ||
        visible(path_, root) || visible(path_, share) ||
        fstat(d.fd, &directory_) || !private_dir(directory_)) return;
    valid_ = true;
  }

  bool interactive() const { return enabled_; }

  // A fork alone must never inherit authorization. Bind to the PID on exec,
  // then check both the live parent and guest credentials on each operation.
  void image(int32_t pid, const char* executable, int argc, const char* const* argv) {
    monitor_ = argc == 2 && !strcmp(executable, session) &&
               !strcmp(argv[1], "--shutdown-monitor") ? pid : 0;
  }
  bool authorized(int32_t pid, uint32_t ruid, uint32_t euid, int32_t parent,
                  bool live, const char* parent_image) const {
    return pid > 1 && pid == monitor_ && !ruid && !euid && parent > 1 && live &&
           parent_image && !strcmp(parent_image, session);
  }

  // State for a read, zero for an accepted write, or a negative Linux errno.
  int step(int action) {
    if (!enabled_) return action == Inspect ? Legacy : -ENOENT;
    if (!valid_) return -EPERM;
    if (busy_.test_and_set(std::memory_order_acquire)) return -EBUSY;
    int result = advance(action);
    busy_.clear(std::memory_order_release);
    return result;
  }

 private:
  static bool private_dir(const struct stat& s) {
    return S_ISDIR(s.st_mode) && s.st_uid == getuid() && (s.st_mode & 07777) == 0700;
  }
  static bool check(int dir, const char* name, const struct stat& token) {
    struct stat st{};
    return !fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) && matches(st, token);
  }
  // No guest-visible long-lived directory handle. Refuse symlinks in any component.
  int directory() const {
    struct open_how how{};
    how.flags = O_CLOEXEC | O_DIRECTORY | O_RDONLY;
    how.resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path_, &how, sizeof how));
    if (fd < 0) return -1;
    struct stat st{};
    if (!fstat(fd, &st) && private_dir(st) && same(st, directory_) &&
        check(fd, "host-interactive", opt_)) return fd;
    close(fd);
    return -1;
  }

  static constexpr const char* names[] = {nullptr, nullptr, "host-halt", "halt-pending",
                                          "halt-cancel-requested", "halt-cancelled", "halt-confirmed"};
  static int locate(int dir, struct stat& token) {
    int found = Idle;
    for (int i = Requested; i <= Confirmed; ++i) {
      struct stat st{};
      if (fstatat(dir, names[i], &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) continue;
        return -errno;
      }
      if (!marker(st)) return -EPERM;
      if (found != Idle) return -EAGAIN;  // A concurrent cancel may have moved the inode.
      found = i;
      token = st;
    }
    return found;
  }

  // Apfelkern: a skipped transition is legitimate only if the previous
  // request is still present in its own verified retirement slot.
  bool retired(int dir) const {
    char name[80];
    snprintf(name, sizeof name, "retired-halt-%llu", static_cast<unsigned long long>(request_.st_ino));
    return check(dir, name, request_);
  }

  int advance(int action) {
    File d{directory()};
    if (d.fd < 0) return -EPERM;
    struct stat current{};
    int state = locate(d.fd, current);
    if (state < 0) return state;
    if (!announced_) {
      struct stat previous{};
      if (state != Idle || !fstatat(d.fd, "halt-ready", &previous, AT_SYMLINK_NOFOLLOW) ||
          errno != ENOENT) return -EPERM;
      if (action == Inspect) return Idle;
      if (action != Ready) return -EINVAL;
      File f{openat(d.fd, "halt-ready", O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600)};
      if (f.fd < 0 || fstat(f.fd, &ready_) || !check(d.fd, "halt-ready", ready_)) return -EPERM;
      announced_ = true;
      return 0;
    }
    if (!check(d.fd, "halt-ready", ready_)) return -EPERM;
    // Apfelkern: the host can atomically withdraw an unclaimed request.
    // Only a new Inspect may bind a replacement. An old Claim can never
    // consume the next host-halt, even if Inspect missed the cancellation.
    if (phase_ == Requested || phase_ == Cancelled) {
      if (state == Idle) phase_ = Idle;
      else if (state == Requested || state == Cancelled) {
        if (!matches(current, request_)) {
          if (!retired(d.fd)) return -EPERM;
          phase_ = Idle;
          if (action != Inspect) return -EAGAIN;
        } else if (phase_ == Cancelled && state == Requested) return -EPERM;
        else if (state == Cancelled) phase_ = Cancelled;
      }
    }
    if ((state == Requested || state == Cancelled) && phase_ == Idle && action == Inspect) {
      request_ = current;
      phase_ = state;
    }
    if (!(phase_ == state || (phase_ == Pending && state == Cancelling)) ||
        (state != Idle && !matches(current, request_))) return -EPERM;
    if (action == Inspect) return state;
    int next;
    if (action == Claim && state == Requested) next = Pending;
    else if (action == Confirm && state == Pending) next = Confirmed;
    else if (action == Cancel && (state == Pending || state == Cancelling)) next = Cancelled;
    else return -EAGAIN;
    // Apfelkern: serialize only a Claim against retirement of the same
    // inode, never against cancellation. Recheck the source *after* taking
    // the lock. A stale observer may be holding an already-retired file.
    const int access = action == Claim ? O_RDONLY | O_NONBLOCK | O_NOCTTY : O_PATH;
    File pin{openat(d.fd, names[state], access | O_CLOEXEC | O_NOFOLLOW)};
    struct stat pinned{};
    if (pin.fd < 0 || fstat(pin.fd, &pinned) || !matches(pinned, request_)) return -EAGAIN;
    if (action == Claim) {
      if (flock(pin.fd, LOCK_EX | LOCK_NB)) return -errno;
      if (!check(d.fd, names[state], request_)) return -EAGAIN;
    }
    // RENAME_NOREPLACE: a host cancellation and a confirmation cannot both win.
    if (syscall(SYS_renameat2, d.fd, names[state], d.fd, names[next], 1u))
      return action == Claim && errno == ENOENT ? -EAGAIN : -errno;
    if (!check(d.fd, names[next], request_) &&
        !(next == Pending && check(d.fd, names[Cancelling], request_))) {
      // Apfelkern: an immediate retry can move a published cancellation
      // before this post-rename check. Only its pinned, unchanged inode in
      // the expected retirement slot may complete the previous operation.
      if (next != Cancelled || !retired(d.fd)) return -EPERM;
    }
    phase_ = next;
    return 0;
  }

  bool enabled_ = false, valid_ = false, announced_ = false;
  int phase_ = Idle;
  int32_t monitor_ = 0;
  std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
  char path_[PATH_MAX]{};
  struct stat directory_{}, opt_{}, ready_{}, request_{};
};

inline Protocol protocol;
}  // namespace apfelkern::halt
