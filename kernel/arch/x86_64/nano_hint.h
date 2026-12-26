// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: keep sparse macOS nano mappings on base pages. A failed hint is harmless.
#if defined(__x86_64__) && defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#include <cerrno>
#include "vm.h"

namespace idroid::vm::nano_hint {
#ifdef MADV_NOHUGEPAGE
// Set once in main, before dispatching guest calls or forking.
inline bool enabled = false;

inline void configure(bool mac) {
  if (!mac) return;
  const int saved = errno;
  enabled = sysconf(_SC_PAGESIZE) == static_cast<long>(kPage);
  errno = saved;
}

// Called only after a successful fresh mmap. Accept precisely the private
// anonymous host flags that the Mach and BSD paths use, never a reservation,
// JIT alias, file, shared object, or protection change.
inline void mapped(void* at, uint64_t length, int prot, int flags) {
  if (!enabled || prot != (PROT_READ | PROT_WRITE) || !length) return;
  const uint64_t addr = reinterpret_cast<uintptr_t>(at);
  if (((addr | length) & (kPage - 1)) || !in_nano(addr, length)) return;
  constexpr int anon = MAP_PRIVATE | MAP_ANONYMOUS;
  const int kind = flags & ~MAP_NORESERVE;
  if (kind != (anon | MAP_FIXED) && kind != (anon | MAP_FIXED_NOREPLACE)) return;
  const int saved = errno;
  (void)madvise(at, length, MADV_NOHUGEPAGE);
  errno = saved;
}
#else
inline void configure(bool) {}
inline void mapped(void*, uint64_t, int, int) {}
#endif
}  // namespace idroid::vm::nano_hint
#endif
