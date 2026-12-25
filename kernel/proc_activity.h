// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include "darwin.h"

namespace idroid::proc {

// Apfelkern: proc_info DIRTYCONTROL arguments and result bits from Darwin
// sys/proc_info.h. The process table owns this state and serializes transitions.
// Process activity is separate from any scheduling/priority policy.
struct Activity {
  enum : uint32_t {
    Track = 1, Idle = 2, Defer = 4, Launch = 8, Repeat = 16, EndOnClean = 32,
    Deferrals = Defer | Repeat,
  };
  enum : int { Enroll = 1, Set = 2, Get = 3, Clear = 4 };
  struct Result { int error; uint32_t value; int signal; };
  uint8_t options;
  bool local;
  bool external;
  bool terminating;

  bool busy() const { return local || external; }

  Result control(int operation, uint32_t flags, bool own) {
    namespace d = idroid::darwin;
    switch (operation) {
      case Get:
        // Only the service's own outstanding work is visible as IS_DIRTY.
        if (!(options & Track)) return {};
        return {0, (options & (Track | Idle | Launch)) | (local ? 4u : 0u), 0};
      case Enroll:
        if (terminating) return {d::EBUSY_, 0, 0};
        if (((flags & (Launch | Idle)) && !(flags & Track)) ||
            ((flags & Deferrals) && !(flags & Idle)) || (flags & Deferrals) == Deferrals)
          return {d::EINVAL_, 0, 0};
        options |= flags & (Track | Idle | Launch | Deferrals | EndOnClean);
        if ((flags & EndOnClean) && (options & Track) && !busy()) return {0, 0, 9};
        return {};
      case Clear:
        if (!(options & Track) || !(flags & (Launch | Deferrals))) return {d::EINVAL_, 0, 0};
        if (flags & Launch) options &= ~Launch;
        if (flags & Deferrals) options &= ~Deferrals;
        return {};
      case Set: {
        if (!(options & Track)) return {d::EINVAL_, 0, 0};
        if (flags && terminating) return {d::EBUSY_, 0, 0};
        bool& marker = own ? local : external;
        if (marker == (flags != 0)) return {d::EALREADY_, 0, 0};
        marker = flags != 0;
        if (marker) return {};
        // Releasing an external hold on an idle service completes its shutdown.
        if (!own && !local) terminating = true;
        if ((terminating && (own || !local)) || ((options & EndOnClean) && !busy()))
          return {0, 0, 9};
        return {};
      }
      default: return {d::EINVAL_, 0, 0};
    }
  }

  Result terminate(bool suspended) {
    terminating = true;
    const int sig = suspended || ((options & Track) && !busy()) ? 9 : 15;
    return {0, static_cast<uint32_t>(sig), sig};
  }
};
}  // namespace idroid::proc
