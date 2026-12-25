// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: notification only. No resource limits, eviction or shutdown decisions.
// The two EVFILT_MEMORYSTATUS note values follow XNU bsd/sys/event_private.h.
// Host inputs use Linux proc_meminfo and the cgroup v2 memory controller.
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace idroid::pressure {
constexpr uint32_t kNormal = 1, kWarn = 2;

struct Headroom {
  bool valid = false;
  bool warning = false;
  bool recovering = true;

  // A warning enters below 15% and clears at 20%. If swap is almost full,
  // warn earlier on a shortfall of immediately available host RAM. Disabled
  // swap and the mere presence of old swapped pages are not warning states.
  void add(uint64_t free, uint64_t total, uint64_t swap_free = 0, uint64_t swap_total = 0) {
    if (!total || free > total) return;
    valid = true;
    const auto percent = [](uint64_t a, uint64_t b) {
      return static_cast<unsigned>((static_cast<__uint128_t>(a) * 100) / b);
    };
    unsigned ram = percent(free, total);
    unsigned swap = swap_total && swap_free <= swap_total ? percent(swap_free, swap_total) : 100;
    warning |= ram < 15 || (ram < 25 && swap < 2);
    recovering &= ram >= 20 && (ram >= 30 || swap >= 5);
  }

  void group(uint64_t used, uint64_t limit, uint64_t inactive_file) {
    // Discount reclaimable file cache. Ignore obsolete/inconsistent stat values.
    if (inactive_file <= used) used -= inactive_file;
    add(used < limit ? limit - used : 0, limit);
  }

  uint32_t state(uint32_t prior) const {
    if (!valid) return prior;
    return warning || (prior == kWarn && !recovering) ? kWarn : kNormal;
  }
};

inline void host(Headroom& h, const char* path) {
  FILE* f = fopen(path, "re");
  if (!f) return;
  char line[160];
  unsigned long long total = 0, avail = UINT64_MAX, swap = 0, left = UINT64_MAX;
  for (int i = 0; i < 64 && fgets(line, sizeof line, f); ++i) {
    if (sscanf(line, "MemTotal: %llu", &total) == 1) continue;
    if (sscanf(line, "MemAvailable: %llu", &avail) == 1) continue;
    if (sscanf(line, "SwapTotal: %llu", &swap) == 1) continue;
    if (sscanf(line, "SwapFree: %llu", &left) == 1) break;
  }
  fclose(f);
  if (avail != UINT64_MAX) h.add(avail, total, left, swap);
}

inline uint64_t read_value(const char* dir, const char* filename, bool stat = false) {
  char path[1200];
  int n = snprintf(path, sizeof path, "%s/%s", dir, filename);
  if (n < 0 || n >= static_cast<int>(sizeof path)) return UINT64_MAX;
  FILE* f = fopen(path, "re");
  if (!f) return UINT64_MAX;
  char line[160];
  unsigned long long result = UINT64_MAX;
  for (int i = 0; i < (stat ? 128 : 1) && fgets(line, sizeof line, f); ++i) {
    if (sscanf(line, stat ? "inactive_file %llu" : "%llu", &result) == 1) break;
  }
  fclose(f);
  return result;  // "max" and unavailable files describe no usable numeric limit.
}

inline void groups(Headroom& h, const char* membership, const char* root) {
  FILE* f = fopen(membership, "re");
  if (!f) return;
  char line[1024], path[1152];
  bool found = false;
  for (int n = 0; n < 32 && fgets(line, sizeof line, f); ++n) {
    if (strncmp(line, "0::/", 4) != 0) continue;
    char* end = strchr(line, '\n');
    if (!end) break;  // never interpret a truncated path as another cgroup
    *end = 0;
    const char* leaf = line + 3;
    if (strstr(leaf, "/..")) break;  // may refer outside the cgroup namespace
    int length = snprintf(path, sizeof path, "%s%s", root, leaf[1] ? leaf : "");
    found = length > 0 && length < static_cast<int>(sizeof path);
    break;
  }
  fclose(f);
  if (!found) return;
  const size_t base = strlen(root);
  // Parent scopes can constrain an otherwise unlimited child.
  for (int depth = 0; depth < 16; ++depth) {
    uint64_t limit = read_value(path, "memory.max");
    uint64_t high = read_value(path, "memory.high");
    if (high < limit) limit = high;
    if (limit && limit != UINT64_MAX) {
      uint64_t used = read_value(path, "memory.current");
      if (used != UINT64_MAX)
        h.group(used, limit, read_value(path, "memory.stat", true));
    }
    char* last = strrchr(path, '/');
    if (!last || last < path + base) break;
    *last = 0;
  }
}

inline uint32_t sample(uint32_t prior) {
  Headroom h;
  host(h, "/proc/meminfo");
  groups(h, "/proc/self/cgroup", "/sys/fs/cgroup");
  return h.state(prior);
}
}  // namespace idroid::pressure
