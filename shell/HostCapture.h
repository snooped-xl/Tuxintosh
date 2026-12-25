// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

class QWidget;
struct xcb_connection_t;

// A paired keyboard and confined pointer grab for a focused Qt/X11 window.
// The caller ends capture on focus loss or hide. active() reports X11's
// grab replies; the compositor retains its own emergency release shortcut.
class HostCapture {
 public:
  HostCapture() = default;
  ~HostCapture();
  HostCapture(const HostCapture&) = delete;
  HostCapture& operator=(const HostCapture&) = delete;

  bool begin(QWidget* panel);
  void end();
  bool active() const { return connection_ != nullptr; }

 private:
  xcb_connection_t* connection_ = nullptr;  // owned by Qt
  std::uint32_t window_ = 0;
  std::uint32_t root_ = 0;
  std::uint32_t mayGrab_ = 0;
};
