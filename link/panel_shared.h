// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include "panel_link.h"

// Optional extension to the loopback panel link. On the existing TCP connection
// the client sends IDBX TMS1 plus a random 96-bit address. Pass a single sealed
// memfd on that abstract Unix socket, then wait for IDBX TMS2 on TCP. TMF1/2
// have the usual damage header but no payload. IDBX TMS3 head seq 0 releases
// the snapshot after copying. During setup, on errors and while a head is busy,
// continue sending ordinary IDBX updates on the original connection.
namespace panel_ipc {
constexpr uint32_t offer = 0x31534d54, ready = 0x32534d54, consumed = 0x33534d54;
constexpr uint32_t primary = 0x31464d54, secondary = 0x32464d54;
// TMS4 requests two slots per head. The receiver can retain a complete
// snapshot as long as its image lives. TMF3/4 select the alternate slot.
// Consumed uses head + 2 for alternates. Old peers stay on ordinary IDBX.
constexpr uint32_t pairOffer = 0x34534d54;
constexpr uint32_t primaryAlt = 0x33464d54, secondaryAlt = 0x34464d54;
constexpr size_t capacity = 3840 * 2160 * 4;  // Per head (up to 4K), demand-paged, never resized.
// TMS5 negotiates paired CPU pages and retains the private socket. A
// complete primary frame at any supported resolution may then travel as one
// dedicated opaque memory FD + GpuInfo on that socket, followed by
// TMG1 width height seq on TCP. The consumer returns IDBX TMR1 slot seq 0
// only after GPU completion. IDBX TMR1 slot seq 1 retires this transport
// without releasing any slot.
constexpr uint32_t gpuOffer = 0x35534d54, gpuFrame = 0x31474d54, gpuRelease = 0x31524d54;
struct GpuInfo {
  uint32_t slot, seq;
  uint64_t size, offset, serial;
  bool valid(uint32_t width = 1920, uint32_t height = 1080) const {
    if ((slot != 0 && slot != 2) || !serial || (offset & 3)) return false;
    if (width < 320 || width > 4095 || height < 320 || height > 4095) return false;
    const uint64_t need = uint64_t(width) * uint64_t(height) * 4u;
    return size >= need && size <= 128u * 1024u * 1024u && offset <= size - need;
  }
};
static_assert(sizeof(GpuInfo) == 32);
// F_SEAL_FUTURE_WRITE (0x10) is missing from some older build headers.
// The original writable mapping stays valid. No peer can obtain another.
constexpr int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL | 0x10;

inline socklen_t address(sockaddr_un& sa, const uint32_t key[3]) {
  sa = {};
  sa.sun_family = AF_UNIX;
  constexpr char prefix[] = "tux-panel-";
  memcpy(sa.sun_path + 1, prefix, sizeof(prefix) - 1);
  memcpy(sa.sun_path + sizeof(prefix), key, 3 * sizeof(*key));
  return offsetof(sockaddr_un, sun_path) + sizeof(prefix) + 3 * sizeof(*key);
}

struct FD {
  int value = -1;
  FD() = default;
  FD(const FD&) = delete;
  FD& operator=(const FD&) = delete;
  ~FD() { reset(); }
  int take() {
    const int fd = value;
    value = -1;
    return fd;
  }

  void reset(int n = -1) {
    if (value >= 0) close(value);
    value = n;
  }
};

// On malformed or truncated messages close every descriptor installed by
// recvmsg, including any that fit in the control buffer before truncation.
inline int singleHandle(msghdr& msg) {
  FD fd;
  size_t count = 0;
  for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len < CMSG_LEN(0)) continue;
    for (size_t off = 0; off + sizeof(int) <= c->cmsg_len - CMSG_LEN(0); off += sizeof(int)) {
      int f;
      memcpy(&f, CMSG_DATA(c) + off, sizeof f);
      fd.reset(f);
      ++count;
    }
  }
  return count == 1 && !(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ? fd.take() : -1;
}

inline bool user(int fd) {
  struct ucred u{};
  socklen_t n = sizeof u;
  return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &n) && n == sizeof u &&
         u.pid > 0 && u.uid == getuid();
}

inline bool local(int fd) {
  sockaddr_in a{};
  socklen_t n = sizeof a;
  return !getpeername(fd, reinterpret_cast<sockaddr*>(&a), &n) && n == sizeof a &&
         a.sin_family == AF_INET && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
}

struct Sender {
  inline static std::atomic<int> active{0};
  uint8_t* pixels = nullptr;
  size_t size = 0;
  bool attempted = false;
  bool offered = false;
  unsigned heads = 0;
  bool paired = false;
  FD peer;
  std::atomic<bool> enabled{false};
  // Zero means free. A 64-bit slot can also represent UINT32_MAX + 1.
  std::atomic<uint64_t> pending[4]{};
  // GPU snapshots and CPU pages have independent lifetimes even when
  // both use the same head, slot number and sequence.
  std::atomic<uint64_t> gpuPending[2]{};

  Sender() = default;
  Sender(const Sender&) = delete;
  Sender& operator=(const Sender&) = delete;
  ~Sender() {
    if (pixels) {
      munmap(pixels, size);
      --active;
    }
  }

  // The control thread owns negotiation. Publish the mapping to the frame
  // thread only after the remote side confirms its read-only view is ready.
  void connectOnce(int tcp, const uint32_t key[3], bool dual, bool pair = false, bool gpu = false) {
    if (attempted || !local(tcp)) return;
    attempted = true;
    FD sock, file;
    sock.reset(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_un sa{};
    const socklen_t len = address(sa, key);
    if (sock.value < 0 || connect(sock.value, reinterpret_cast<sockaddr*>(&sa), len) ||
        !user(sock.value)) return;
    file.reset(int(syscall(SYS_memfd_create, "tux-panel", 3 /* CLOEXEC | ALLOW_SEALING */)));
    const size_t bytes = capacity * (dual ? 2 : 1) * (pair ? 2 : 1);
    if (file.value < 0 || ftruncate(file.value, bytes)) return;
    if (active.fetch_add(1) >= 2) {
      --active;
      return;
    }

    // Until delivery succeeds, neither the slot nor its memory belongs to
    // this connection. Release both immediately on any setup failure.
    void* map = mmap(nullptr, bytes, PROT_WRITE | PROT_READ, MAP_SHARED, file.value, 0);
    char tag = 1;
    if (map == MAP_FAILED || fcntl(file.value, F_ADD_SEALS, seals) < 0 ||
        madvise(map, bytes, MADV_DONTFORK) || !sendHandle(sock.value, file.value, &tag, sizeof tag)) {
      if (map != MAP_FAILED) munmap(map, bytes);
      --active;
      return;
    }
    pixels = static_cast<uint8_t*>(map);
    size = bytes;
    heads = dual ? 2 : 1;
    paired = pair;
    if (pair && gpu) peer.reset(sock.take());
    offered = true;
  }

  bool sendGpu(GpuInfo info, int fd, uint32_t width = 1920, uint32_t height = 1080) {
    if (!enabled.load(std::memory_order_acquire) || peer.value < 0 ||
        !info.valid(width, height) || fd < 0 || gpuPending[info.slot / 2].load() ||
        !sendHandle(peer.value, fd, &info, sizeof info)) return false;
    gpuPending[info.slot / 2].store(uint64_t(info.seq) + 1);
    return true;
  }

  bool releaseGpu(uint32_t slot, uint32_t seq) {
    uint64_t expect = uint64_t(seq) + 1;
    return (slot == 0 || slot == 2) &&
           gpuPending[slot / 2].compare_exchange_strong(expect, 0);
  }

  void accept() {
    if (offered) enabled.store(true, std::memory_order_release);
  }

  uint8_t* buffer(unsigned h) {
    if (h >= 4 || !enabled.load(std::memory_order_acquire) ||
        h % 2 >= heads || (h >= 2 && !paired) || pending[h].load()) return nullptr;
    return pixels + capacity * (h % 2 + (h / 2) * heads);
  }

  void hold(unsigned h, uint32_t seq) {
    if (h < 4) pending[h].store(uint64_t(seq) + 1);
  }

  void release(unsigned h, uint32_t seq) {
    uint64_t expect = uint64_t(seq) + 1;
    if (h < 4) pending[h].compare_exchange_strong(expect, 0);
  }

 private:
  static bool sendHandle(int sock, int fd, void* bytes, size_t length) {
    iovec iov{bytes, length};
    msghdr msg{};
    alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int))]{};
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof ctl;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    auto* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(length);
  }
};

struct Receiver {
  FD listener, peer;
  bool retainPeer = false;
  uint8_t* pixels = nullptr;
  size_t size = 0;

  Receiver() = default;
  Receiver(const Receiver&) = delete;
  Receiver& operator=(const Receiver&) = delete;
  ~Receiver() { reset(); }

  void reset() {
    resetSockets();
    retainPeer = false;
    if (pixels) munmap(pixels, size);
    pixels = nullptr;
    size = 0;
  }

  bool start(const uint32_t key[3], bool dual, bool pair = false) {
    reset();
    size = capacity * (dual ? 2 : 1) * (pair ? 2 : 1);
    listener.reset(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_un sa{};
    const socklen_t len = address(sa, key);
    if (listener.value < 0 || bind(listener.value, reinterpret_cast<sockaddr*>(&sa), len) ||
        listen(listener.value, 1)) {
      reset();
      return false;
    }
    return true;
  }

  // A false result with a live listener can be retried on the next timer tick.
  bool receive() {
    if (listener.value < 0) return false;
    if (peer.value < 0) {
      peer.reset(accept4(listener.value, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
      if (peer.value < 0) return false;
      if (!user(peer.value)) {
        reset();
        return false;
      }
    }

    char tag = 0;
    iovec iov{&tag, 1};
    msghdr msg{};
    alignas(cmsghdr) char ctl[CMSG_SPACE(2 * sizeof(int))]{};
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof ctl;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    const auto n = recvmsg(peer.value, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    listener.reset();
    FD sock;
    sock.reset(peer.take());
    if (n < 0) return false;

    // Close every descriptor installed by recvmsg, including extra ones in
    // malformed or truncated messages. Never map before validating the seals.
    FD fd;
    fd.reset(singleHandle(msg));
    if (n != 1 || tag != 1 || fd.value < 0) return false;
    const int actual = fcntl(fd.value, F_GET_SEALS);
    struct stat st{};
    if (actual < 0 || (actual & seals) != seals || fstat(fd.value, &st) ||
        !S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_size != off_t(size)) return false;
    void* map = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd.value, 0);
    if (map == MAP_FAILED) return false;
    if (madvise(map, size, MADV_DONTFORK)) {
      munmap(map, size);
      return false;
    }
    pixels = static_cast<uint8_t*>(map);
    if (retainPeer) peer.reset(sock.take());
    return true;
  }

  // The TCP header is sent after the local datagram. A missing datagram
  // means this stream is out of sync. Never wait for one on the UI thread.
  // Success transfers a single close-on-exec descriptor to the caller.
  int receiveGpu(GpuInfo& info, uint32_t width = 1920, uint32_t height = 1080) {
    if (!pixels || peer.value < 0 || !retainPeer) return -1;
    GpuInfo frame{};
    iovec iov{&frame, sizeof frame};
    msghdr msg{};
    alignas(cmsghdr) char ctl[CMSG_SPACE(2 * sizeof(int))]{};
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof ctl;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    const auto n = recvmsg(peer.value, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (n < 0) return -1;
    FD fd;
    fd.reset(singleHandle(msg));
    if (n != ssize_t(sizeof frame) || fd.value < 0 || !frame.valid(width, height)) return -1;
    info = frame;
    return fd.take();
  }

 private:
  void resetSockets() {
    listener.reset();
    peer.reset();
  }
};

}  // namespace panel_ipc
