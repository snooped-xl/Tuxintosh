// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 -O2 -pthread tests/panel_transport.cpp -o build/panel-transport-test

#include "../kernel/panel_transport.h"

#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

using namespace idroid::hostlink;

static void check(size_t width, size_t stride, size_t rows, size_t limit) {
  std::vector<uint8_t> header(32), pixels(rows * stride);
  for (size_t i = 0; i < header.size(); ++i) header[i] = 0x80 + i;
  for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = (i * 23 + 7) % 251;
  std::vector<uint8_t> expected(header);
  for (size_t row = 0; row < rows; ++row) {
    auto p = pixels.begin() + row * stride;
    expected.insert(expected.end(), p, p + width);
  }
  std::vector<uint8_t> sent;
  size_t calls = 0;
  auto write = [&](const msghdr* m, int flags) -> ssize_t {
    assert(m->msg_iovlen && m->msg_iovlen <= 128 && (flags & MSG_NOSIGNAL));
    if (++calls % 7 == 0) { errno = EINTR; return -1; }
    size_t wrote = 0;
    for (size_t i = 0; i < m->msg_iovlen && wrote < limit; ++i) {
      auto& vec = m->msg_iov[i];
      const auto* data = static_cast<const uint8_t*>(vec.iov_base);
      const size_t n = std::min(limit - wrote, vec.iov_len);
      sent.insert(sent.end(), data, data + n);
      wrote += n;
    }
    if (sent.size() == expected.size()) assert(!(flags & MSG_MORE));
    return static_cast<ssize_t>(wrote);
  };
  assert(sendPanelRows(write, header.data(), header.size(), pixels.data(), width, stride, rows));
  assert(sent == expected);
  if (width == stride && limit >= expected.size()) assert(calls == 1);

  // A throttled stream socket exercises the real sendmsg path and peer closure.
  int pair[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  int size = 4096;
  assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) == 0);
  std::vector<uint8_t> received;
  std::thread reader([&] {
    uint8_t part[1023];
    for (;;) {
      ssize_t n = read(pair[1], part, sizeof part);
      if (n < 0 && errno == EINTR) continue;
      assert(n >= 0);
      if (!n) break;
      received.insert(received.end(), part, part + n);
    }
    close(pair[1]);
  });
  assert(sendPanelFrame(pair[0], header.data(), header.size(), pixels.data(), width, stride, rows));
  assert(shutdown(pair[0], SHUT_WR) == 0);
  reader.join();
  assert(received == expected);
  assert(!sendPanelFrame(pair[0], header.data(), header.size(), pixels.data(), width, stride, rows));
  close(pair[0]);
}

int main() {
  check(4, 4, 1, 1);
  check(4, 68, 257, 3);
  check(64, 80, 127, 32);
  check(128, 132, 128, 160);
  check(256, 260, 255, 31);
  check(1912, 2048, 1080, 8191);
  check(3840, 3840, 600, SIZE_MAX);
  puts("Panel stream passed for contiguous and strided snapshots, short writes, EINTR and peer closure");
}
