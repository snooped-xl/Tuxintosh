// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
#ifdef __x86_64__
// Apfelkern: on x86_64 mach_absolute_time counts nanoseconds (timebase 1/1).
inline constexpr uint64_t kTimebaseNumer = 1, kTimebaseDenom = 1;
inline constexpr uint64_t kFrequency = 1000000000;
#else
inline constexpr uint64_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint64_t kFrequency = 24000000;
#endif
#ifdef __x86_64__
bool cpu_has(uint64_t mask);  // Apfelkern: the capabilities installed in this process
#endif
uint64_t frequency();
uint64_t absolute_time();
}  // namespace idroid::commpage
