// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <sys/socket.h>
#include <sys/uio.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace idroid::hostlink {

// Apfelkern: send exactly the same packed rows as before, directly from a
// private frame snapshot. Never retain a scanout lock across socket writes.
// The first batch includes the header so TCP_NODELAY needn't send it alone.
template <typename Send>
bool sendPanelRows(Send send, const void* header, size_t headerSize, const uint8_t* pixels,
                   size_t rowBytes, size_t stride, size_t rows) {
  if (!header || !headerSize || !pixels || !rowBytes || stride < rowBytes || !rows ||
      rows > SIZE_MAX / stride) return false;
  if (rowBytes == stride) {
    rowBytes *= rows;
    rows = 1;
  }
  constexpr size_t batch = 128;
  iovec vec[batch];
  vec[0] = {const_cast<void*>(header), headerSize};
  size_t count = 1;
  for (size_t row = 0; row < rows;) {
    while (row < rows && count < batch) {
      vec[count++] = {const_cast<uint8_t*>(pixels + row * stride), rowBytes};
      ++row;
    }
    msghdr message{};
    message.msg_iov = vec;
    message.msg_iovlen = count;
    const int flags = MSG_NOSIGNAL | (row < rows ? MSG_MORE : 0);
    while (message.msg_iovlen) {
      const ssize_t result = send(&message, flags);
      if (result < 0 && errno == EINTR) continue;
      if (result <= 0) return false;
      size_t sent = static_cast<size_t>(result);
      while (sent >= message.msg_iov->iov_len) {
        sent -= message.msg_iov->iov_len;
        ++message.msg_iov;
        if (!--message.msg_iovlen) break;
      }
      if (sent) {
        if (!message.msg_iovlen) return false;
        auto& tail = *message.msg_iov;
        tail.iov_base = static_cast<uint8_t*>(tail.iov_base) + sent;
        tail.iov_len -= sent;
      }
    }
    count = 0;
  }
  return true;
}

inline bool sendPanelFrame(int fd, const void* header, size_t headerSize, const uint8_t* pixels,
                           size_t rowBytes, size_t stride, size_t rows) {
  return sendPanelRows([fd](const msghdr* message, int flags) { return sendmsg(fd, message, flags); },
                       header, headerSize, pixels, rowBytes, stride, rows);
}

}  // namespace idroid::hostlink
