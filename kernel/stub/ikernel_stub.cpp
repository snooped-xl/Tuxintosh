// SPDX-License-Identifier: GPL-3.0-or-later

// ikernel-stub: a stand-in for ikernel until the x86_64 port runs guest code (PLAN.md,
// phase 2). It takes the command line of iDroid's ikernel (kernel/main.cpp), serves the
// panel link (link/panel_link.h) with a test picture, and logs the input it receives. The
// shell is developed and tested against it. It runs no guest code.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "panel_link.h"

namespace {

bool send_all(int fd, const void* p, size_t n) {
  const char* c = static_cast<const char*>(p);
  while (n) {
    ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
    if (w <= 0) return false;
    c += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

// The test picture: a gradient, a bar that moves with the sequence, a square at the pointer.
void draw(std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t seq, float tx, float ty, bool down) {
  const uint32_t bar = (seq * 8) % w;
  const int cx = static_cast<int>(tx * static_cast<float>(w)), cy = static_cast<int>(ty * static_cast<float>(h));
  for (uint32_t y = 0; y < h; ++y) {
    uint8_t* row = &px[static_cast<size_t>(y) * w * 4];
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t r = static_cast<uint8_t>(x * 255 / w), g = static_cast<uint8_t>(y * 255 / h), b = 96;
      if (x >= bar && x < bar + 6) r = g = b = 255;
      const int dx = static_cast<int>(x) - cx, dy = static_cast<int>(y) - cy;
      if (dx > -12 && dx < 12 && dy > -12 && dy < 12) {
        r = 255;
        g = down ? 64 : 255;
        b = 64;
      }
      row[x * 4] = r;
      row[x * 4 + 1] = g;
      row[x * 4 + 2] = b;
      row[x * 4 + 3] = 255;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  int port = kPanelDefaultPort;
  unsigned w = 1280, h = 800;
  const char* root = "(none)";
  const char* program = "(none)";
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--panel-port") && i + 1 < argc) port = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--panel") && i + 1 < argc) sscanf(argv[++i], "%ux%u", &w, &h);
    else if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
    else if (argv[i][0] == '-' && i + 1 < argc) ++i;  // other ikernel options take one value
    else if (argv[i][0] != '-') { program = argv[i]; break; }
  }
  if (w < 320 || w > 4096 || h < 320 || h > 4096) w = 1280, h = 800;
  setvbuf(stderr, nullptr, _IOLBF, 0);
  fprintf(stderr, "ikernel-stub: no guest code runs. root %s, program %s, panel %ux%u, port %d\n", root,
          program, w, h, port);

  int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(ls, 1) != 0) {
    perror("ikernel-stub: panel link");
    return 1;
  }

  std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
  uint32_t seq = 0;
  for (;;) {
    int c = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) continue;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    fprintf(stderr, "ikernel-stub: panel client connected\n");
    const uint32_t power[4] = {kPanelPower, 1, 60, 0};
    bool ok = send_all(c, power, sizeof power);
    float tx = 0.5f, ty = 0.5f;
    bool down = false;
    uint8_t in[kPanelMotionMessage];
    size_t have = 0;
    while (ok) {
      draw(px, w, h, seq, tx, ty, down);
      const uint32_t head[4] = {kPanelFrame, w, h, seq++};
      ok = send_all(c, head, sizeof head) && send_all(c, px.data(), px.size());
      pollfd pfd{c, POLLIN, 0};
      // Up to 100 ms a frame. Input makes the next frame come at once.
      while (ok && poll(&pfd, 1, 100) > 0) {
        ssize_t r = recv(c, in + have, sizeof in - have, 0);
        if (r <= 0) { ok = false; break; }
        have += static_cast<size_t>(r);
        for (;;) {
          uint32_t m[5];
          if (have < kPanelClientMessage) break;
          memcpy(m, in, sizeof m);
          const size_t len = m[0] == kPanelMotion ? kPanelMotionMessage : kPanelClientMessage;
          if (have < len) break;
          if (m[0] == kPanelTouch) {
            memcpy(&tx, &m[3], 4);
            memcpy(&ty, &m[4], 4);
            down = m[2] == kTouchDown || m[2] == kTouchMove;
            if (m[2] != kTouchMove)
              fprintf(stderr, "ikernel-stub: touch finger %u phase %u at %.3f %.3f\n", m[1], m[2], tx, ty);
          } else if (m[0] == kPanelPointer) {
            static uint32_t buttons;  // log a change of the buttons, not each move
            memcpy(&tx, &m[1], 4);
            memcpy(&ty, &m[2], 4);
            down = m[3] != 0;
            if (m[3] != buttons) fprintf(stderr, "ikernel-stub: pointer buttons %#x at %.3f %.3f\n", m[3], tx, ty);
            buttons = m[3];
          } else if (m[0] == kPanelKey) {
            fprintf(stderr, "ikernel-stub: key page %#x usage %#x %s\n", m[1], m[2], m[3] ? "down" : "up");
          } else if (m[0] == kPanelWheel) {
            float d;
            memcpy(&d, &m[1], 4);
            fprintf(stderr, "ikernel-stub: wheel %.2f\n", d);
          }
          memmove(in, in + len, have - len);
          have -= len;
        }
        pfd.revents = 0;
        break;
      }
    }
    close(c);
    fprintf(stderr, "ikernel-stub: panel client gone\n");
  }
}
