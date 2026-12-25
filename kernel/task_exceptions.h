// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: task exception registrations for Intel macOS. ABI from the
// macOS SDK mach/task.h, mach/exception_types.h, mach/i386/exception.h
// and mach/i386/thread_status.h. This only manages the registered rights
// and attributes. Synchronous faults still follow the guest signal path.
#pragma once
#include <cstdint>

namespace idroid::exceptions {

constexpr unsigned kTypes = 14;  // EXC_TYPES_COUNT, including reserved type zero
constexpr uint32_t kMask = (1u << kTypes) - 2;
constexpr unsigned kDescriptors = 32;  // fixed MIG reply descriptor array

struct Action {
  uint64_t key;  // one send right, identified by port slot and generation
  uint32_t behavior;
  uint32_t flavor;
  bool operator==(const Action&) const = default;
};

inline bool valid(uint32_t behavior, uint32_t flavor) {
  // The top three behavior flags are MACH_EXCEPTION_*.
  const uint32_t base = behavior & 0x1fffffffu;
  // 14 and 15 are internal saved-state flavors. Zero means no state.
  return base >= 1 && base <= 5 && (flavor <= 13 || (flavor >= 16 && flavor <= 25));
}

// Old rights stay in the kernel until kernel_send queues them. Never insert
// temporary names into the caller or rely on the caller to clean up a failed
// reply. Each group has one independently owned send right.
struct Reply {
  uint32_t count = 0;
  Action actions[kTypes];
  uint32_t masks[kTypes];

  bool add(Action action, uint32_t bit) {
    for (unsigned j = 0; j < count; ++j) {
      if (actions[j] == action) {
        masks[j] |= bit;
        return false;
      }
    }
    actions[count] = action;
    masks[count++] = bit;
    return true;
  }

  unsigned pack(uint32_t* out) const {
    out[0] = count;
    for (unsigned i = 0; i < count; ++i) {
      out[1 + i] = masks[i];
      out[1 + count + i] = actions[i].behavior;
      out[1 + 2 * count + i] = actions[i].flavor;
    }
    return (1 + count * 3) * sizeof(uint32_t);
  }
};
}  // namespace idroid::exceptions
