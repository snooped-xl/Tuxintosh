// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Tuxintosh: a single physical inventory shared by sysctl, Mach and the
// commpage. The Linux page allocator still determines memory pressure.
#include <cpuid.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace tuxintosh::pc {
inline uint64_t installed, base_hz, max_hz;
inline unsigned cores, width_mm, height_mm;
inline char brand[49], vendor[13];
inline unsigned vendor_id, product_id;
inline char screen_name[14];

// Keep host serial numbers out of the guest. Only the visible model is needed.
inline bool monitor(const char* spec) {
  unsigned vid, pid;
  int n = 0;
  if (sscanf(spec, "%u,%u,%n", &vid, &pid, &n) != 2 || n <= 0 ||
      !vid || vid >= 32768 || !pid || pid > 65535) return false;
  const size_t size = strlen(spec + n);
  if (!size || size >= sizeof screen_name) return false;
  for (size_t i = 0; i < size; ++i) {
    unsigned char c = spec[n + i];
    if (c < 32 || c > 126) return false;
  }
  memcpy(screen_name, spec + n, size + 1);
  vendor_id = vid;
  product_id = pid;
  return true;
}

inline char discrete_name[256];
inline unsigned discrete_mib;

// A Vulkan device-local allocation budget can include host-visible heaps.
// Use the dedicated capacity only if the selected adapter also matches.
inline bool video_memory(const char* spec) {
  unsigned mib;
  int n = 0;
  if (sscanf(spec, "%u,%n", &mib, &n) != 1 || n <= 0 || mib == 0 || mib > (1u << 22)) return false;
  const char* name = spec + n;
  const size_t length = strlen(name);
  if (!length || length >= sizeof discrete_name) return false;
  for (size_t i = 0; i < length; ++i)
    if (static_cast<unsigned char>(name[i]) < 32 || name[i] == 127) return false;
  memcpy(discrete_name, name, length + 1);
  discrete_mib = mib;
  return true;
}

inline void identify() {
  unsigned a = 0, b = 0, c = 0, d = 0;
  __cpuid(0, a, b, c, d);
  memcpy(vendor, &b, 4);
  memcpy(vendor + 4, &d, 4);
  memcpy(vendor + 8, &c, 4);
  if (__get_cpuid_max(0x80000000, nullptr) >= 0x80000004) {
    for (int i = 0; i < 3; ++i) {
      __cpuid(0x80000002 + i, a, b, c, d);
      const unsigned r[] = {a, b, c, d};
      memcpy(brand + 16 * i, r, 16);
    }
    char* start = brand;
    while (*start == ' ') ++start;
    memmove(brand, start, strlen(start) + 1);
    for (size_t n = strlen(brand); n && brand[n - 1] == ' '; --n) brand[n - 1] = 0;
  }
}
inline bool configure(const char* input) {
  unsigned count, mhz, boost, w, h;
  unsigned long long bytes;
  char end;
  if (sscanf(input, "%u,%u,%u,%llu,%u,%u%c", &count, &mhz, &boost, &bytes, &w, &h, &end) != 6) return false;
  if (count > 0 && count <= sysconf(_SC_NPROCESSORS_CONF)) cores = count;
  if (mhz >= 100 && mhz <= 20000) base_hz = mhz * 1000000ull;
  if (boost >= mhz && boost <= 20000) max_hz = boost * 1000000ull;
  if (bytes >= (1ull << 29) && bytes < (1ull << 52)) installed = bytes;
  if (w >= 100 && h >= 100 && w <= 2500 && h <= 2500) { width_mm = w; height_mm = h; }
  return true;
}

inline int physical(int logical) {
  if (logical <= 0) return 1;
  unsigned count = cores && cores <= static_cast<unsigned>(logical) ? cores : static_cast<unsigned>(logical);
  // macOS user space expects the logical CPU count to be a multiple of the
  // physical count. Hybrid x86 CPUs (SMT P-cores and non-SMT E-cores) do not
  // satisfy that, so report the largest divisor the host can support.
  while (count > 1 && logical % static_cast<int>(count) != 0) --count;
  return static_cast<int>(count);
}
inline uint64_t memory(uint64_t total) { return installed >= total ? installed : total; }
}  // namespace tuxintosh::pc
