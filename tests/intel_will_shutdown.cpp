// SPDX-License-Identifier: GPL-3.0-or-later
// Compile on Linux with c++ -std=c++20 tests/intel_will_shutdown.cpp -o will-shutdown-test
#include <cassert>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kernel/will_shutdown.h"

namespace idroid::trap {
// Generated host fixtures stand in for guest memory. The sentinel is never dereferenced.
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (src < 4096) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (dst < 4096) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}

static uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
int main() {
  using idroid::trap::will_shutdown_ctl;
  namespace d = idroid::darwin;
  auto* mem = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  auto& value = *new (mem) std::atomic<int32_t>(0);
  int32_t old = -1, one = 1, zero = 0, invalid = 2;
  int64_t wide = INT64_MAX;
  uint64_t len = 0;
  assert(!will_shutdown_ctl(value, 501, 0, addr(&len), 0, 0).err && len == 4);
  assert(!will_shutdown_ctl(value, 501, addr(&old), addr(&len), 0, 0).err && old == 0);
  assert(will_shutdown_ctl(value, 501, 0, 0, addr(&one), 4).err == d::EPERM_);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&zero), 4).err == d::EINVAL_);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&invalid), 4).err == d::EINVAL_);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&one), 2).err == d::EINVAL_);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&wide), 8).err == d::ERANGE_);
  assert(will_shutdown_ctl(value, 0, 0, 0, 1, 4).err == d::EFAULT_);
  assert(will_shutdown_ctl(value, 0, 1, addr(&len), addr(&one), 4).err == d::EFAULT_);
  len = 2;
  assert(will_shutdown_ctl(value, 0, addr(&old), addr(&len), addr(&one), 4).err == d::ENOMEM_);
  assert(value.load() == 0);
  len = 4;
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    old = -1;
    wide = 1;
    auto result = will_shutdown_ctl(value, 0, addr(&old), addr(&len), addr(&wide), 8);
    _exit(result.err || old != 0 || len != 4);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(!will_shutdown_ctl(value, 501, addr(&old), addr(&len), 0, 0).err && old == 1);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&one), 4).err == d::EINVAL_);
  assert(will_shutdown_ctl(value, 0, 0, 0, addr(&zero), 4).err == d::EINVAL_);
  assert(value.load() == 1);
  std::atomic<int32_t> next_boot{0};
  assert(!will_shutdown_ctl(next_boot, 0, addr(&old), addr(&len), addr(&one), 4).err);
  assert(old == 0 && next_boot.load() == 1);
  assert(munmap(mem, 4096) == 0);
}
