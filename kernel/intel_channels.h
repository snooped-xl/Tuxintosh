// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: a connected socket or a pipe cannot be reopened through /proc.
// Preserve its open file description across a Mach fileport transfer using
// private queues inherited before the first fork. Inspired by iDroid's
// kernel/fileport.cpp, 0318f3a5ea842a37cb8cc779f2373659717581d6.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace apfelkern::channels {
constexpr unsigned count = 48;
constexpr uint64_t tag = 1ull << 61;
constexpr int first = 1280;
struct Pair { int tx, rx; };
struct Shared {
  std::atomic<uint64_t> next{1};
  std::atomic<uint64_t> key[count]{};
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);
inline Shared* state = nullptr;
inline Pair pairs[count];
inline unsigned used = 0;
inline bool tagged(uint64_t key) { return (key & ~(tag - 1)) == tag; }

inline void init() {
  if (state) return;
  void* mem = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return;
  state = new (mem) Shared{};
  for (; used < count; ++used) {
    int f[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, f)) break;
    const int tx = fcntl(f[0], F_DUPFD_CLOEXEC, first);
    const int rx = fcntl(f[1], F_DUPFD_CLOEXEC, first);
    close(f[0]);
    close(f[1]);
    if (tx < 0 || rx < 0) {
      if (tx >= 0) close(tx);
      if (rx >= 0) close(rx);
      break;
    }
    pairs[used] = {tx, rx};
  }
}
inline bool internal(int fd) {
  if (fd < first) return false;
  for (unsigned i = 0; i < used; ++i)
    if (fd == pairs[i].tx || fd == pairs[i].rx) return true;
  return false;
}
inline bool eligible(int fd) {
  struct stat st;
  if (internal(fd) || fstat(fd, &st)) return false;
  if (S_ISFIFO(st.st_mode)) return true;
  if (!S_ISSOCK(st.st_mode)) return false;
  sockaddr_storage peer{};
  socklen_t n = sizeof peer;
  return getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &n) == 0 && peer.ss_family == AF_UNIX;
}
struct Envelope {
  uint64_t value{};
  iovec io{&value, sizeof value};
  alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
  msghdr msg{};
  Envelope() {
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
  }
};

inline uint64_t publish(int fd) {
  if (!eligible(fd)) { errno = EINVAL; return 0; }
  for (unsigned i = 0; i < used; ++i) {
    if (state->key[i].load(std::memory_order_relaxed)) continue;
    const uint64_t serial = state->next.fetch_add(1, std::memory_order_relaxed);
    const uint64_t key = tag | ((serial << 6) & (tag - 1)) | i;
    uint64_t empty = 0;
    if (!state->key[i].compare_exchange_strong(empty, key)) continue;
    Envelope e;
    e.value = key;
    auto* c = CMSG_FIRSTHDR(&e.msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    ssize_t n;
    do n = sendmsg(pairs[i].tx, &e.msg, MSG_DONTWAIT | MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
    if (n == sizeof key) return key;
    state->key[i].store(0);
    return 0;
  }
  errno = ENFILE;
  return 0;
}

inline int copy(uint64_t key) {
  const unsigned i = key & 63;
  if (!tagged(key) || i >= used || state->key[i].load() != key) { errno = EBADF; return -1; }
  Envelope e;
  ssize_t n;
  do n = recvmsg(pairs[i].rx, &e.msg, MSG_PEEK | MSG_DONTWAIT); while (n < 0 && errno == EINTR);
  if (n < 0) return -1;
  auto* c = CMSG_FIRSTHDR(&e.msg);
  if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    // A concurrent final drop can reassign the queue after the first check.
    // The generation travels with the descriptor. Never take another entry.
    if (c->cmsg_len == CMSG_LEN(sizeof fd) && n == sizeof key && e.value == key &&
        !(e.msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) return fd;
    close(fd);
    if (c->cmsg_len >= CMSG_LEN(sizeof(int) * 2)) {
      memcpy(&fd, CMSG_DATA(c) + sizeof(int), sizeof fd);
      close(fd);
    }
  }
  errno = EBADF;
  return -1;
}
inline void drop(uint64_t key) {
  const unsigned i = key & 63;
  if (!tagged(key) || i >= used) return;
  uint64_t expected = key;
  if (!state->key[i].compare_exchange_strong(expected, UINT64_MAX)) return;
  // With no ancillary buffer Linux releases the queued open file description.
  uint64_t data;
  ssize_t n;
  do n = recv(pairs[i].rx, &data, sizeof data, MSG_DONTWAIT); while (n < 0 && errno == EINTR);
  if (n == sizeof data || (n < 0 && errno == EAGAIN)) state->key[i].store(0);
}
}  // namespace apfelkern::channels
