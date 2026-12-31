// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 tests/panel_feedback.cpp -o build/panel-feedback-test
#include "../shell/PanelTiming.h"

#include <cassert>
#include <cerrno>
#include <fstream>
#include <sys/wait.h>

int main() {
  alarm(8);
  char dir[] = "/tmp/panel-feedback.XXXXXX";
  assert(mkdtemp(dir));
  const std::string log = std::string(dir) + "/frames";
  const std::string path = std::string(dir) + "/feedback";
  sockaddr_un dest{};
  dest.sun_family = AF_UNIX;
  assert(path.size() < sizeof dest.sun_path);
  memcpy(dest.sun_path, path.c_str(), path.size() + 1);
  const int reader = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  assert(reader >= 0);
  assert(bind(reader, reinterpret_cast<sockaddr*>(&dest), sizeof dest) == 0);

  const auto present = [](PanelTiming& panel, bool head) {
    panel.received();
    panel.received(); // Two deliveries coalesced into one draw.
    panel.beginPaint();
    panel.beginUpload();
    panel.endUpload(true, head);
    panel.painted(1920, 1080);
    panel.composing();
    panel.swapped(head, !head);
    panel.painted(1920, 1080); // Exposure redraw is not a new update.
    panel.swapped(head, true);
    panel.received();
    panel.painted(100, 100);
    panel.clear(); // Power down before swap.
    panel.swapped(head, true);
    assert(!panel.pending());
  };

  setenv("TUX_PANEL_STAGES", "1", 1);
  setenv("TUX_PANEL_TIMING_LOG", log.c_str(), 1);
  setenv("TUX_PANEL_TIMING_SOCKET", path.c_str(), 1);
  // A non-private destination must be ignored, even when explicitly set.
  assert(!chmod(dir, 0755));
  const pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    PanelTiming panel;
    present(panel, false);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(access(log.c_str(), F_OK) < 0 && errno == ENOENT);
  assert(!chmod(dir, 0700));
  PanelTiming left, right;
  present(left, false);
  present(right, true);
  present(left, false);

  const std::string side = log + ".stages";
  std::ifstream input(log), stages(side);
  for (int i = 0; i < 3; ++i) {
    char packet[160]{}, sentinel;
    assert(recv(reader, packet, sizeof packet - 1, 0) > 0);
    std::string line;
    assert(std::getline(input, line));
    assert(line.rfind(std::string(packet, strlen(packet) - 1) + " ", 0) == 0);
    int head, seq, active, width, height;
    unsigned long long start, drawn, end;
    assert(sscanf(line.c_str(), "T1 %d %d %llu %llu %d %llu %d %d %c",
                  &head, &seq, &start, &end, &active, &drawn,
                  &width, &height, &sentinel) == 8);
    assert(head == i % 2 && seq == i / 2 + 1 && active == !head);
    assert(start && start <= drawn && drawn <= end && width == 1920 && height == 1080);
    assert(std::getline(stages, line));
    unsigned long long entry, upload, uploaded, compose;
    int display, serial, full, rotated;
    assert(sscanf(line.c_str(), "S1 %d %d %llu %llu %llu %llu %d %d %c",
                  &display, &serial, &entry, &upload, &uploaded, &compose, &full,
                  &rotated, &sentinel) == 8);
    assert(display == head && serial == seq && full && rotated == head);
    assert(start <= entry && entry <= upload && upload <= uploaded &&
           uploaded <= drawn && drawn <= compose && compose <= end);
  }
  char dummy;
  assert(!input.get(dummy) && !stages.get(dummy));
  assert(recv(reader, &dummy, 1, 0) == -1 && errno == EAGAIN);
  // Missing or backlogged listeners must never block the desktop.
  for (int i = 0; i < 500; ++i) present(left, false);
  close(reader);
  assert(!unlink(path.c_str()));
  present(left, false);
  assert(!unlink(side.c_str()));
  assert(!unlink(log.c_str()));
  assert(!rmdir(dir));
  puts("Panel feedback passed");
}
