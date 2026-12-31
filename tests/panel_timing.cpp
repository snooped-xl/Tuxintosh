// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 -O2 tests/panel_timing.cpp -o build/panel-timing-test

#include "../kernel/hostlink.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

namespace idroid::hostlink {
int g_refresh_hz = kPanelDefaultHz;
}

int main() {
  using namespace idroid::hostlink;
  assert(panelRefreshHz() == 60);
  for (int rate = kPanelMinHz; rate <= kPanelMaxHz; ++rate) {
    g_refresh_hz = rate;
    assert(panelRefreshHz() == rate);
    assert(panelSendHz(true) == rate);
    assert(panelSendHz(false) == (rate < 30 ? rate : 30));
    PanelPacer pacer;
    constexpr uint64_t start = 42000000000000ull;
    uint64_t now = start;
    for (int frame = 0; frame <= rate * 20; ++frame) {
      const uint64_t due = pacer.deadline(now, rate);
      assert(due == start + uint64_t(frame) * 1000000000 / rate);
      now = due + 600000;  // Simulated sleep overshoot and work between frames.
    }
    now += 2000000000;
    assert(pacer.deadline(now, rate) == now);  // No burst after a long idle.
    assert(pacer.deadline(now, rate) == now + 1000000000ull / rate);
    const int changed = rate == 72 ? 30 : 72;
    assert(pacer.deadline(now, changed) == now);
    assert(pacer.deadline(now, changed) == now + 1000000000ull / changed);

    constexpr uint64_t second = 1000000000;
    PanelVBlank vbl;
    vbl.schedule(start, rate, true, false);
    assert(!vbl.due && !vbl.next);  // No VBL timer for unpaced transactions by themselves.
    for (int i = 0; i < 2 * rate; ++i) {
      const uint64_t phase = start + (i * second + rate - 1) / rate;
      const uint64_t due = start + ((i + 1) * second + rate - 1) / rate;
      const uint64_t next = start + ((i + 2) * second + rate - 1) / rate;
      const uint64_t prepare = PanelVBlank::prepareAt(due, rate);
      assert(phase < prepare && prepare < due && due - prepare <= 4200000);
      assert((due - prepare) * 3 <= due - phase);
      if (rate == 72) assert(due - prepare == 4200000);
      assert(PanelVBlank::prepareAt(0, rate) == 0);
      PanelReadbackSlot left, right;
      assert(left.available(phase, rate));
      // A new or idle head waits for VBL. Only consecutive frames can
      // start early, and the two heads do not borrow each other's slots.
      assert(left.earlyReadAt(phase, due, rate) == due);
      left.take(phase, rate);
      const auto read = left.earlyReadAt(due, next, rate);
      assert(read > due && read < next && read - due <= 1000000);
      assert(right.earlyReadAt(due, next, rate) == next);
      const auto idle = right.earlyReadAt(next - 1, next, rate);
      assert(idle > next && idle - (next - 1) <= 3000000);
      if (rate == 180) {
        assert(idle - (next - 1) == 2777777);
        assert(read - due == 694444);
      }
      assert(left.earlyReadAt(due, next, changed) >= next);
      assert(left.earlyReadAt(due + second, next + second, rate) == next + second);
      assert(left.earlyReadAt(next - 1, next, rate) > next);
      assert(!left.available(phase, rate) && !left.available(due-1, rate));
      assert(right.available(due-1, rate));
      right.take(due-1, rate);
      assert(left.available(due, rate) && right.available(due, rate));
      left.take(due+1, rate);
      assert(!left.available(next-1, rate) && left.available(next, rate));
      left.take(next+2*second, rate);
      assert(!left.available(next+2*second+1, rate));
      vbl = {};
      vbl.schedule(phase, rate, false, false);
      assert(vbl.due == due && vbl.next == next);  // Paced commits, including second rollover.
      vbl = {};
      for (uint64_t sample : {phase, (phase + due) / 2, due - 1, due, next - 1}) {
        vbl.schedule(sample, rate, true, true);
        assert(vbl.due == due && vbl.next == next);  // Interruptions never defer a VBL.
      }
      vbl.schedule(next + 2 * second, rate, true, true);
      assert(vbl.due == next + 2 * second && vbl.next > vbl.due);
      vbl.schedule(next + 2 * second, rate, true, false);
      assert(!vbl.due && !vbl.next);
    }
  }
  g_refresh_hz = 0;
  assert(panelRefreshHz() == kPanelDefaultHz);
  g_refresh_hz = kPanelMaxHz + 1;
  assert(panelRefreshHz() == kPanelDefaultHz);
  puts("Panel timing passed for 10 through 300 Hz, legacy clients and idle recovery");
}
