// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: EVFILT_VNODE. The Darwin note values are the public interface in
// sys/event.h. Linux watches inodes, so aliases and independent kqueues can
// share a watch descriptor. The kevent lock serializes this table and reads.
#pragma once

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace apfelkern::vnode {

constexpr uint32_t kDelete = 1, kWrite = 2, kExtend = 4, kAttrib = 8,
                   kLink = 16, kRename = 32, kRevoke = 64;
constexpr uint64_t kEpollTag = 1ull << 61;  // not an fd, network event or edge token

template <int N>
class Watches {
  static_assert(N < UINT16_MAX);
  static constexpr int kBuckets = 1024;
  struct Entry {
    int wd, fd;
    uint16_t next;  // slot plus one, 0 at end
    bool directory;
    uint32_t interest;
    dev_t dev;
    ino_t ino;
    off_t size;
    uint64_t links;
  };
  int notify_ = 0;  // always duplicated high, so zero keeps this table in BSS
  int count_ = 0;
  uint16_t heads_[kBuckets]{};
  Entry entries_[N]{};

  // Above the guest's close-on-spawn sweep. The duplicate is also how a
  // guest dup2 can take this number without losing any pending notifications.
  int attach(int epoll, int source) {
    int fd = fcntl(source, F_DUPFD_CLOEXEC, 1024);
    if (fd < 0) return errno;
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = kEpollTag;
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &ev) < 0) {
      int err = errno;
      close(fd);
      return err;
    }
    notify_ = fd;
    return 0;
  }

  void finish(int epoll) {
    epoll_ctl(epoll, EPOLL_CTL_DEL, notify_, nullptr);
    close(notify_);
    notify_ = 0;
  }

  // A directory's children can see many content and metadata changes.
  // Subscribe to membership only. Add masks when several users watch the
  // same inode, since inotify otherwise replaces the first user's mask.
  static int subscribe(int notify, int fd, bool directory, uint32_t interest) {
    char name[48];
    snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    uint32_t mask = IN_DELETE_SELF | IN_MASK_ADD;
    if (interest & kRename) mask |= IN_MOVE_SELF;
    if (interest & (kDelete | kLink | kAttrib)) mask |= IN_ATTRIB;
    if (directory && (interest & (kWrite | kLink)))
      mask |= IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
    if (!directory && (interest & (kWrite | kExtend))) mask |= IN_MODIFY;
    return inotify_add_watch(notify, name, mask);
  }

  // An unlink changes the link count immediately but Linux defers
  // IN_DELETE_SELF for an open file until its last descriptor is closed.
  // Size distinguishes an overwrite or truncation from an extension.
  static uint32_t changes(Entry& e, uint32_t mask, bool child) {
    uint32_t notes = 0;
    if (child) {
      if (!(mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))) return 0;
      notes = kWrite;
      if (!(mask & IN_ISDIR) || !(e.interest & kLink)) return notes;
    } else {
      if (mask & IN_MOVE_SELF) notes |= kRename;
      if (mask & IN_DELETE_SELF) notes |= kDelete;
      if (mask & IN_UNMOUNT) notes |= kRevoke;
      if (mask & IN_MODIFY) notes |= kWrite;
      if (!(mask & (IN_MODIFY | IN_ATTRIB | IN_Q_OVERFLOW))) return notes;
      if ((mask & IN_MODIFY) && !(e.interest & kExtend)) return notes;
    }
    struct stat st{};
    if (fstat(e.fd, &st) != 0 || st.st_dev != e.dev || st.st_ino != e.ino) return 0;
    if (st.st_nlink != e.links) {
      notes |= kLink;
      if (!st.st_nlink) notes |= kDelete;
      e.links = st.st_nlink;
    } else if (mask & IN_ATTRIB) {
      notes |= kAttrib;
    }
    if (!e.directory && (mask & (IN_MODIFY | IN_Q_OVERFLOW))) {
      if (st.st_size > e.size) notes |= kExtend;
      e.size = st.st_size;
    }
    // A lost directory change or data write requires a rescan. Do not
    // invent terminal events such as a rename, unmount or deletion.
    if (mask & IN_Q_OVERFLOW) notes |= kWrite | kAttrib;
    return notes;
  }

 public:
  int fd() const { return notify_ ? notify_ : -1; }

  int move(int epoll) {
    int old = notify_;
    if (int err = attach(epoll, old)) return err;
    epoll_ctl(epoll, EPOLL_CTL_DEL, old, nullptr);
    return 0;  // caller closes or replaces old
  }

  int add(int epoll, int slot, int fd, uint32_t interest) {
    struct stat st{};
    if (fstat(fd, &st) < 0) return errno;
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return ENOTSUP;
    if (!notify_) {
      int raw = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
      if (raw < 0) return errno;
      int err = attach(epoll, raw);
      close(raw);
      if (err) return err;
    }
    // This magic link follows the already-open file through a rename. Never
    // re-resolve the original path, which may now name a different inode.
    int wd = subscribe(notify_, fd, S_ISDIR(st.st_mode), interest);
    if (wd < 0) {
      int err = errno;
      if (!count_) finish(epoll);
      return err;
    }
    uint16_t& head = heads_[wd % kBuckets];
    entries_[slot] = {wd, fd, head, S_ISDIR(st.st_mode), interest,
                      st.st_dev, st.st_ino, st.st_size, st.st_nlink};
    head = static_cast<uint16_t>(slot + 1);
    ++count_;
    return 0;
  }

  int update(int slot, uint32_t interest) {
    Entry& e = entries_[slot];
    if (interest & ~e.interest) {
      struct stat st{};
      if (fstat(e.fd, &st) < 0) return errno;
      if (e.dev != st.st_dev || e.ino != st.st_ino) return EBADF;
      int wd = subscribe(notify_, e.fd, e.directory, interest);
      if (wd < 0) return errno;
      if (wd != e.wd) return ESTALE;
      e.size = st.st_size;
      e.links = st.st_nlink;
    }
    e.interest = interest;
    return 0;
  }

  void remove(int epoll, int slot) {
    Entry& e = entries_[slot];
    uint16_t& head = heads_[e.wd % kBuckets];
    uint16_t* p = &head;
    while (*p && *p != slot + 1) p = &entries_[*p - 1].next;
    if (!*p) return;
    *p = e.next;
    if (!--count_) {
      finish(epoll);
      return;
    }
    for (uint16_t i = head; i; i = entries_[i - 1].next)
      if (entries_[i - 1].wd == e.wd) return;
    inotify_rm_watch(notify_, e.wd);
  }

  // No new thread or periodic polling. Level-triggered epoll will return
  // again if an active writer outpaces this bounded batch under the lock.
  template <class Signal>
  void drain(Signal signal) {
    if (!notify_) return;
    alignas(inotify_event) uint8_t bytes[4096];
    for (int batch = 0; batch < 4; ++batch) {
      ssize_t n;
      do n = read(notify_, bytes, sizeof bytes); while (n < 0 && errno == EINTR);
      if (n <= 0) return;
      for (size_t pos = 0; pos + sizeof(inotify_event) <= static_cast<size_t>(n);) {
        const auto* ev = reinterpret_cast<const inotify_event*>(bytes + pos);
        pos += sizeof *ev + ev->len;
        if (ev->mask & IN_IGNORED) continue;
        const bool overflow = ev->mask & IN_Q_OVERFLOW;
        if (ev->wd < 0 && !overflow) continue;
        int first = overflow ? 0 : ev->wd % kBuckets;
        int end = overflow ? kBuckets : first + 1;
        for (int b = first; b < end; ++b) {
          for (uint16_t i = heads_[b]; i; i = entries_[i - 1].next) {
            Entry& e = entries_[i - 1];
            if (overflow || e.wd == ev->wd)
              signal(i - 1, changes(e, ev->mask, ev->len != 0));
          }
        }
      }
      if (n < static_cast<ssize_t>(sizeof bytes - sizeof(inotify_event) - 256)) break;
    }
  }

  void reset_after_fork() {
    // Both open file descriptions belong to the parent too. Never remove
    // a watch or a registration from them in the child.
    if (notify_) close(notify_);
    notify_ = 0;
    count_ = 0;
    memset(heads_, 0, sizeof heads_);
  }
};

}  // namespace apfelkern::vnode
