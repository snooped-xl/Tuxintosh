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
