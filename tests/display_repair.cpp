// SPDX-License-Identifier: GPL-3.0-or-later
#include "../shell/DisplayRepair.h"
#include <cassert>
#include <cstdio>
#include <map>

using namespace tuxintosh::display;
using Action = DisplayRepair::Action;
constexpr Output left{0, 0, 1920, 1080, 1, 72};
constexpr Output right{1920, 0, 1920, 1080, 1, 72};

int main() {
  // Public controller and private custom timing controller both export
  // these flags. Ordinary app, single-display and Wayland recovery stay out.
  std::map<std::string_view, std::string_view> flags{
      {"TUX_DUAL_DISPLAY", "1"}, {"TUX_PRIVATE_BUS", "1"},
      {"XDG_SESSION_DESKTOP", "Tuxintosh"}, {"XDG_SESSION_TYPE", "wayland"},
      {"WAYLAND_DISPLAY", "mock"}, {"HYPRLAND_INSTANCE_SIGNATURE", "mock_12345"}};
  const auto env = [&flags](const char* key) { return flags[key]; };
  assert(canRepair(true, true, "xcb", env));
  assert(!canRepair(false, true, "xcb", env));
  assert(!canRepair(true, false, "xcb", env));
  assert(!canRepair(true, true, "wayland", env));
  for (auto& [key, value] : flags) {
    if (key == "TUX_SINGLE_DISPLAY") continue;
    auto original = value;
    value = "";
    assert(!canRepair(true, true, "xcb", env));
    value = original;
  }
  flags["TUX_SINGLE_DISPLAY"] = "1";
  assert(!canRepair(true, true, "xcb", env));

  DisplayRepair repair(left, right);
  auto displaced = [&] { return repair.sample(left, right, true, true, false); };
  auto correct = [&] { return repair.sample(left, right, true, false, true); };
  assert(!repair.addedRight() && displaced() == Action::Stop);
  repair.lostRight();
  assert(displaced() == Action::Stop && repair.addedRight());
  assert(displaced() == Action::Wait);
  repair.changed();
  assert(displaced() == Action::Wait);
  assert(correct() == Action::Wait);
  assert(displaced() == Action::Wait && displaced() == Action::MoveRight);
  assert(correct() == Action::Wait && correct() == Action::Stop);
  assert(displaced() == Action::Stop);

  repair.lostRight();
  assert(repair.addedRight());
  assert(correct() == Action::Wait && correct() == Action::Stop);
  repair.lostRight();
  assert(repair.addedRight() && displaced() == Action::Wait);
  repair.lostRight();
  assert(displaced() == Action::Stop && repair.addedRight());
  assert(displaced() == Action::Wait && displaced() == Action::MoveRight);
  // Ignored placement cannot trigger a fullscreen loop.
  for (int i = 0; i < 6; ++i) assert(displaced() == Action::Wait);
  assert(displaced() == Action::Unconfirmed && displaced() == Action::Stop);

  for (auto other : {Output{0, 0, 1920, 1080, 1, 72}, Output{1920, 1, 1920, 1080, 1, 72},
                     Output{1920, 0, 1280, 720, 1, 72}, Output{1920, 0, 1920, 1080, 2, 72},
                     Output{1920, 0, 1920, 1080, 1, 60}}) {
    repair.lostRight();
    assert(repair.addedRight());
    for (int i = 0; i < 8; ++i) assert(repair.sample(left, other, true, true, false) == Action::Wait);
    assert(displaced() == Action::Unconfirmed);
  }
  repair.lostRight();
  assert(repair.addedRight());
  for (int i = 0; i < 3; ++i) {
    assert(repair.sample(left, right, false, true, false) == Action::Wait);
    assert(repair.sample(left, right, true, false, false) == Action::Wait);
  }
  // Too little time left to move and confirm the placement.
  assert(displaced() == Action::Wait && displaced() == Action::Wait);
  assert(displaced() == Action::Unconfirmed);
  repair.lostRight();
  assert(repair.addedRight() && displaced() == Action::Wait);
  repair.disable();  // missing primary, or a third display
  assert(displaced() == Action::Stop);
  repair.lostRight();
  assert(!repair.addedRight());
  DisplayRepair mirrored(left, left);
  mirrored.lostRight();
  assert(!mirrored.addedRight());
  std::puts("OK display repair gates, reconnect, jitter, placement, timeout and incompatible layouts");
}
