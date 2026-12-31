// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string_view>

namespace tuxintosh::display {

// Both login controllers select the dual kernel explicitly. XCB supplies the
// global window coordinates needed to tell a displaced surface from a good one.
inline bool canRepair(bool dual, bool fullscreen, std::string_view platform, const auto& env) {
  return dual && fullscreen && platform == "xcb" &&
         env("TUX_DUAL_DISPLAY") == "1" && env("TUX_SINGLE_DISPLAY") != "1" &&
         env("TUX_PRIVATE_BUS") == "1" && env("XDG_SESSION_DESKTOP") == "Tuxintosh" &&
         env("XDG_SESSION_TYPE") == "wayland" && env("WAYLAND_DISPLAY") != "" &&
         env("HYPRLAND_INSTANCE_SIGNATURE") != "";
}

struct Output {
  int x, y, width, height;
  double scale, hz;
  bool operator==(const Output&) const = default;
};

// Only the existing second window may move. No display configuration or
// changes to the guest's two framebuffers. A lost primary invalidates the
// original pair even if Qt recycles its connector name.
class DisplayRepair {
 public:
  enum class Action { Stop, Wait, MoveRight, Unconfirmed };

  DisplayRepair(Output left, Output right) : left_(left), right_(right) {
    if (left.x != 0 || left.y != 0 || right.x != left.width || right.y != 0 ||
        left.width <= 0 || left.height <= 0 || left.width != right.width || left.height != right.height ||
        left.scale != 1 || right.scale != 1 || !(left.hz > 0 && right.hz > 0))
      disable();
  }
  void disable() { state_ = Disabled; }
  void lostRight() {
    if (state_ != Disabled) state_ = Missing;
  }
  bool addedRight() {
    if (state_ != Missing) return false;
    state_ = Settling;
    stable_ = ticks_ = 0;
    return true;
  }
  void changed() { stable_ = 0; }

  // Sample every 200 ms after a replacement arrives. Two consecutive good
  // samples precede the single move. Bound the whole attempt, including verification.
  Action sample(Output left, Output right, bool primaryPlaced, bool rightOnLeft, bool rightPlaced) {
    if (state_ != Settling && state_ != Verifying) return Action::Stop;
    if (++ticks_ > 8) {
      state_ = Idle;
      return Action::Unconfirmed;
    }
    if (left != left_ || right != right_ || !primaryPlaced || (!rightOnLeft && !rightPlaced)) {
      changed();
      return Action::Wait;
    }
    const int placement = rightPlaced ? 1 : -1;
    if (stable_ != placement) {
      stable_ = placement;
      return Action::Wait;
    }
    if (rightPlaced) {
      state_ = Idle;
      return Action::Stop;
    }
    if (state_ == Verifying || ticks_ > 6) return Action::Wait;
    state_ = Verifying;
    return Action::MoveRight;
  }

 private:
  enum { Idle, Missing, Settling, Verifying, Disabled } state_ = Idle;
  Output left_, right_;
  int ticks_ = 0;
  int stable_ = 0;  // Last valid placement. -1 on the left, +1 on the right.
};

}  // namespace tuxintosh::display
