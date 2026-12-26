// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Apfelkern: Linux cgroup v2 memory.swap.current and memory.swap.max are bytes.
// An occupied swap slot can be cold for hours. Notify only on *recent growth*
// near a finite limit, and never influence memory policy or process selection.
#include <cstdint>

namespace idroid::pressure {
struct SwapReading {
  uint64_t device, inode, limit, used;
};
struct SwapSample {
  static constexpr unsigned kDepth = 16;
  SwapReading levels[kDepth];
  SwapReading host;
  bool tight, roomy;  // independent entry and recovery thresholds
  void global(uint64_t total_kib, uint64_t available_kib, uint64_t swap_kib, uint64_t free_kib) {
    // An unlimited desktop can still encounter host reclaim. Require low
    // RAM headroom as well as high, rising swap for that shared source.
    if (!total_kib || available_kib > total_kib) return;
    const __uint128_t scaled = static_cast<__uint128_t>(available_kib) * 100;
    tight = scaled < static_cast<__uint128_t>(total_kib) * 30;
    roomy = scaled >= static_cast<__uint128_t>(total_kib) * 35;
    if (free_kib <= swap_kib && swap_kib <= UINT64_MAX / 1024)
      host = {0, UINT64_MAX, swap_kib * 1024, (swap_kib - free_kib) * 1024};
  }
};
struct SwapWindow {
  static constexpr uint64_t sec = 1000000000ull;
  struct Tick { uint64_t ns, used; };
  Tick ticks[8];
  uint64_t device, inode, limit, below;
  uint64_t quiet, floor;
  unsigned count;
  bool warning, missing;

  // Each caller supplies one scope and at most one observation per second.
  bool update(uint64_t now, const SwapReading& value, bool roomy, bool global = false, bool tight = true) {
    if (!value.inode || value.used == UINT64_MAX) {
      // A missing read never counts as healthy time. Keep a live edge
      // briefly, expire absent sources and discard any old growth history.
      // Apfelkern: tolerate one missed five-second poll. Repeated failed
      // reads retain the existing three-second ceiling, measured from
      // the last valid sample. No time is credited toward recovery.
      if (count && now >= ticks[count - 1].ns &&
          now - ticks[count - 1].ns <= (missing ? 3 : 6) * sec) {
        missing = true;
        below = quiet = 0;
        return warning;
      }
      if (count) *this = {};
      return false;
    }
    if (!value.limit || value.limit == UINT64_MAX) {
      if (count) *this = {};
      return false;
    }
    if (device != value.device || inode != value.inode || limit != value.limit) {
      *this = {};
      device = value.device;
      inode = value.inode;
      limit = value.limit;
    }
    const uint64_t used = value.used;
    if (count) {
      if (now <= ticks[count - 1].ns) return warning;
      // Apfelkern: a polling application may be the only observer.
      // Credit at most five seconds per healthy interval. A failed read
      // clears the timers above and a missing minute is never a burst.
      const auto last = ticks[count - 1];
      const auto gap = now - last.ns;
      if (warning && gap >= 30 * sec &&
          (used <= limit / 2 || (roomy && (global || used <= last.used)))) {
        warning = false;
        below = quiet = 0;
      }
      if (gap > 5 * sec) {
        if (below) below += gap - 5 * sec;
        if (quiet) quiet += gap - 5 * sec;
      }
    }
    // Apfelkern: keep one sample straddling the five-second boundary,
    // with at most one second of jitter. Never compare stale readings.
    unsigned start = 0;
    while (start < count && now - ticks[start].ns > 6 * sec) ++start;
    while (start + 1 < count && now - ticks[start + 1].ns >= 5 * sec) ++start;
    if (count == 8 && !start) ++start;
    if (start) {
      count -= start;
      for (unsigned i = 0; i < count; ++i) ticks[i] = ticks[i + start];
    }
    if (warning) {
      if (used > limit / 2 && !(global && roomy)) below = 0;
      else if (!below) below = now;
      // A finite group can retain cold pages indefinitely. Clear the
      // advisory after 30 quiet seconds with ample host and group RAM.
      // Restart that clock if growth exceeds 4 MiB (less on small scopes).
      const uint64_t drift = limit < (1ull << 30) ? limit / 256 : 4ull << 20;
      if (!roomy || global) quiet = 0;
      else if (!quiet || (used > floor && used - floor > drift)) { quiet = now; floor = used; }
      else if (used < floor) floor = used;
      if ((below && now - below >= 10 * sec) || (quiet && now - quiet >= 30 * sec)) {
        warning = false;
        below = quiet = 0;
      }
    } else if ((!global || tight) && count &&
               static_cast<__uint128_t>(used) * 10 >= static_cast<__uint128_t>(limit) * 7) {
      // Require a substantial burst. Scale down only for a small limit.
      const uint64_t growth = limit < (1ull << 30) ? (limit + 15) / 16 : (64ull << 20);
      if (used >= ticks[0].used && used - ticks[0].used >= growth) warning = true;
    }
    missing = false;
    ticks[count++] = {now, used};
    return warning;
  }
};
struct SwapHistory {
  SwapWindow scope[SwapSample::kDepth], host;
  uint64_t stamp, host_stamp;  // Apfelkern: last valid host RAM reading
  uint32_t native;
  bool advisory;
  bool advance(uint64_t now, const SwapSample& sample) {
    if (!now || now <= stamp) return advisory;
    stamp = now;
    advisory = host.update(now, sample.host, sample.roomy, true, sample.tight);
    for (unsigned i = 0; i < SwapSample::kDepth; ++i)
      advisory |= scope[i].update(now, sample.levels[i], sample.roomy);
    return advisory;
  }
};
}  // namespace idroid::pressure
