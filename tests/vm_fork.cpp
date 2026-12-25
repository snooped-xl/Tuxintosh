// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections tests/vm_fork.cpp -o build/host/vm-fork
// Host-only: exercise the production fork guard and the pre-exec GPU release.
#include "../kernel/vm.cpp"

#include <cassert>
#include <pthread.h>
#include <sys/wait.h>
#include <thread>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) { abort(); }
namespace memobj {
static unsigned unmaps;
void on_unmap(uint64_t, uint64_t) { ++unmaps; }
}  // namespace memobj
}  // namespace idroid

using namespace idroid;

static std::atomic<bool> published{false};
static void check_snapshot() {
  // A reset in the child alone would still permit a torn bitmap snapshot.
  assert(vm::g_lock.test(std::memory_order_relaxed));
  assert(published.load(std::memory_order_acquire));
}

int main() {
  constexpr uint64_t start = vm::kHeapRangeLo;
  constexpr uint64_t bytes = 3 * vm::kPage;
  constexpr uint64_t middle = start + vm::kPage;
  auto* reservation = mmap(reinterpret_cast<void*>(start), bytes, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  assert(reservation == reinterpret_cast<void*>(start));
  assert(!pthread_atfork(check_snapshot, nullptr, nullptr));
  for (int pass = 0; pass < 16; ++pass) {
    published = false;
    std::atomic<bool> held{false}, finish{false};
    std::thread modifier([&] {
      vm::Guard guard;
      held.store(true, std::memory_order_release);
      while (!finish.load(std::memory_order_acquire)) std::this_thread::yield();
      vm::set_range((start - vm::kGuestLo) / vm::kPage, 3, true);
      published.store(true, std::memory_order_release);
    });
    while (!held.load(std::memory_order_acquire)) std::this_thread::yield();
    finish.store(true, std::memory_order_release);
    const pid_t pid = vm::fork_with_map_lock();
    assert(pid >= 0);
    if (!pid) {
      assert(!vm::g_lock.test(std::memory_order_relaxed));
      assert(vm::mapped_bytes() == bytes);
      vm::release(middle, vm::kPage);
      assert(memobj::unmaps == 1);
      assert(vm::is_free(middle, vm::kPage));
      assert(!vm::is_free(start, vm::kPage));
      assert(!vm::is_free(middle + vm::kPage, vm::kPage));
      assert(vm::mapped_bytes() == bytes - vm::kPage);
      assert(vm::claim(middle, vm::kPage));
      _exit(0);
    }
    modifier.join();
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(memobj::unmaps == 0 && vm::mapped_bytes() == bytes);
    assert(!vm::is_free(middle, vm::kPage));
    vm::mark(start, bytes, false);
    assert(vm::mapped_bytes() == 0);
  }
  assert(!munmap(reservation, bytes));
  puts("VM fork snapshot and early child GPU-window release passed");
}
