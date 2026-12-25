// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "darwin.h"
#include "trap.h"

namespace idroid::trap {

// Apfelkern: XNU's sysctl_willshutdown in IOPMrootDomain.cpp authorizes a
// single transition per boot. sysctl_io_number returns the old value first.
// A host request by itself is not an accepted transition in the guest.
inline Sys will_shutdown_ctl(std::atomic<int32_t>& value, uint32_t euid,
                             uint64_t oldp, uint64_t oldlenp, uint64_t newp, uint64_t newlen) {
  namespace d = idroid::darwin;
  if (newp && euid) return Sys::fail(d::EPERM_);
  if (oldp && !oldlenp) return Sys::fail(d::EFAULT_);
  if (oldlenp) {
    uint64_t cap = 0, size = sizeof(int32_t);
    if (oldp && !copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
    if (oldp) {
      const int32_t old = value.load(std::memory_order_acquire);
      if (cap < size) return Sys::fail(d::ENOMEM_);
      if (!copy_out(oldp, &old, sizeof old)) return Sys::fail(d::EFAULT_);
    }
    if (!copy_out(oldlenp, &size, sizeof size)) return Sys::fail(d::EFAULT_);
  }
  if (!newp) return Sys::ok();
  int32_t next;
  if (newlen == sizeof(int64_t)) {
    int64_t wide;
    if (!copy_in(&wide, newp, sizeof wide)) return Sys::fail(d::EFAULT_);
    next = static_cast<int32_t>(wide);
    if (next != wide) return Sys::fail(d::ERANGE_);
  } else {
    if (newlen < sizeof next) return Sys::fail(d::EINVAL_);
    if (!copy_in(&next, newp, sizeof next)) return Sys::fail(d::EFAULT_);
  }
  int32_t zero = 0;
  if (next != 1 || !value.compare_exchange_strong(zero, next, std::memory_order_acq_rel))
    return Sys::fail(d::EINVAL_);
  return Sys::ok();
}
}  // namespace idroid::trap
