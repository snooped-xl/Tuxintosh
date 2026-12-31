// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Darwin F_SETNOSIGPIPE is used by both ends of the ScreenCaptureKit
// transport. A closed peer must still result in EPIPE. Never install a
// process-wide SIG_IGN or lose another thread's SIGPIPE.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tuxintosh::pipe_signal {
// Sparse BSS, copied by fork. Store no extra fd: retaining a duplicate
// of a pipe would prevent the other end from observing EOF.
constexpr unsigned limit = 65536;
inline std::atomic<uint64_t> marks[limit]{};
inline uint64_t identity(const struct stat& st) {
  return (static_cast<uint64_t>(st.st_ino) ^
         (static_cast<uint64_t>(st.st_dev) * 0x9e3779b97f4a7c15ULL)) | (1ULL<<63);
}
inline void forget(int fd) {
  if (static_cast<unsigned>(fd)<limit && marks[fd].load(std::memory_order_relaxed))
    marks[fd].store(0,std::memory_order_release);
}
inline bool enabled(int fd) {
  if (static_cast<unsigned>(fd)>=limit) return false;
  const auto id=marks[fd].load(std::memory_order_acquire);
  if (!id) return false;
  struct stat st;
  return !fstat(fd,&st) && id==identity(st);
}
inline void duplicated(int from,int to) {
  if (to==from || static_cast<unsigned>(to)>=limit) return;
  if (enabled(from)) marks[to].store(marks[from].load(std::memory_order_acquire),std::memory_order_release);
  else forget(to);
}
inline int configure(int fd,bool set,bool value) {
  struct stat st;
  if (fstat(fd,&st)<0) return -1;
  if (static_cast<unsigned>(fd)>=limit) { errno=EINVAL;return -1; }
  const auto id=identity(st);
  if (!set) return marks[fd].load(std::memory_order_acquire)==id;
  marks[fd].store(value?id:0,std::memory_order_release);
  // Existing aliases share the setting. Do not conflate two opens of
  // the same file, or the read and write ends of an anonymous pipe.
  constexpr int query=1027;  // Linux F_DUPFD_QUERY (6.10+)
  if (fcntl(fd,query,fd)==1) {
    if (DIR* dir=opendir("/proc/self/fd")) {
      while (auto* item=readdir(dir)) {
        char* end=nullptr;
        const long n=strtol(item->d_name,&end,10);
        if (!end || *end || n<0 || n>=limit || n==fd || n==dirfd(dir)) continue;
        if (fcntl(fd,query,static_cast<int>(n))==1)
          marks[n].store(value?id:0,std::memory_order_release);
      }
      closedir(dir);
    }
  }
  return 0;
}
template<typename Write>
inline ssize_t perform(int fd,Write op) {
  if (!enabled(fd)) return op();
  sigset_t mask,old,pending;
  sigemptyset(&mask);
  sigaddset(&mask,SIGPIPE);
  int err=pthread_sigmask(SIG_BLOCK,&mask,&old);
  if (err) { errno=err;return -1; }
  bool existing=sigpending(&pending)!=0 || sigismember(&pending,SIGPIPE);
  const ssize_t result=op();
  const int saved=errno;
  if (result<0 && saved==EPIPE && !existing) {
    timespec zero{};
    while (sigtimedwait(&mask,nullptr,&zero)<0 && errno==EINTR) {}
  }
  pthread_sigmask(SIG_SETMASK,&old,nullptr);
  errno=saved;
  return result;
}
}  // namespace tuxintosh::pipe_signal
