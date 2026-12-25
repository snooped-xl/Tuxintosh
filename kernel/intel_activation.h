// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: launchd's activated Unix listeners are shared as Mach fileports.
// On Linux a child may not be allowed to duplicate its parent's socket with
// pidfd_getfd. Use inherited unnamed queues instead, with one immutable slot
// per distinct listener. Based on the shared-queue approach in tiann/iDroid
// 0318f3a5ea842a37cb8cc779f2373659717581d6 kernel/fileport.cpp. There is
// no external endpoint. A consumer must have the corresponding Mach right.
#include "intel_channels.h"
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/socket.h>
#include <unistd.h>

namespace apfelkern::activation {
constexpr unsigned count = 16;
constexpr uint64_t tag = 0x4000000000000000ULL;
struct Slot {
  int in, out;
  uint64_t cookie;
};
inline Slot slots[count]{};
inline unsigned used = 0;
inline pid_t creator = -1;
inline std::mutex writer;
inline void init() {
  creator = getpid();
  for (auto& s : slots) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) break;
    int in = fcntl(pair[0], F_DUPFD_CLOEXEC, 1152);
    int out = fcntl(pair[1], F_DUPFD_CLOEXEC, 1152);
    close(pair[0]);
    close(pair[1]);
    if (in < 0 || out < 0) {
      if (in >= 0) close(in);
      if (out >= 0) close(out);
      break;
    }
    s = {in, out, 0};
    ++used;
  }
}
inline bool internal(int fd) {
  if (fd < 1152) return false;
  if (channels::internal(fd)) return true;
  for (unsigned i = 0; i < used; ++i)
    if (slots[i].in == fd || slots[i].out == fd) return true;
  return false;
}
struct Envelope {
  uint64_t record;
  iovec io{&record, sizeof record};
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
  if (creator != getpid() || !used) return 0;
  int listening = 0, domain = 0;
  socklen_t n = sizeof(int);
  if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &n) || !listening ||
      getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &n) || domain != AF_UNIX)
    return 0;
  uint64_t cookie;
  n = sizeof cookie;
  if (getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie, &n) || !cookie) return 0;
  std::lock_guard lock(writer);  // only the first process ever takes this lock
  for (unsigned i = 0; i < used; ++i) {
    Slot& s = slots[i];
    if (s.cookie == cookie) return tag + i;
    if (s.cookie) continue;
    Envelope e;
    e.record = tag + i;
    auto* c = CMSG_FIRSTHDR(&e.msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    if (sendmsg(s.in, &e.msg, MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof e.record) return 0;
    s.cookie = cookie;
    return e.record;
  }
  return 0;
}
inline int copy(uint64_t key) {
  if (key < tag || key - tag >= used) {
    errno = EBADF;
    return -1;
  }
  Envelope e;
  ssize_t r;
  do {
    r = recvmsg(slots[key - tag].out, &e.msg, MSG_PEEK | MSG_DONTWAIT);
  } while (r < 0 && errno == EINTR);
  if (r < 0) return -1;
  auto* c = CMSG_FIRSTHDR(&e.msg);
  if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
      c->cmsg_len == CMSG_LEN(sizeof(int))) {
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    if (r == sizeof e.record && key == e.record && !(e.msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC))) return fd;
    close(fd);
  }
  errno = EBADF;
  return -1;
}
}  // namespace apfelkern::activation
