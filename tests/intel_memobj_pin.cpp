// SPDX-License-Identifier: GPL-3.0-or-later
// Host only, no guest or firmware. From the project root:
// c++ -std=c++20 -O1 -pthread -Ikernel -Ikernel/arch/x86_64 -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_memobj_pin.cpp kernel/shm.cpp -o build/host/memobj-pin
// timeout 10s build/host/memobj-pin
#include "../kernel/ipc.cpp"
#include "../kernel/memobj.cpp"

#include <cassert>
#include <thread>
#include <sys/wait.h>
#include <type_traits>

static char scratch[] = "./pin-test-XXXXXX";
namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) { abort(); }
[[noreturn]] void fatal(const char*, ...) { abort(); }
namespace iosurface { void port_gone(uint32_t) { abort(); } }
namespace gpu { void event_port_gone(uint64_t) { abort(); } }
namespace proc { int map_scan_pids(int32_t (&)[kMaxProcs], int32_t&) { return 0; } }  // no mapped guest pages
namespace path { const char* shm_dir() { return scratch; } }
}  // namespace idroid

using namespace idroid;
static ipc::Ipc space;
static ipc::Entry names[ipc::kMaxNames];
static uint32_t reverse[ipc::kMaxPorts];
static memobj::Table table;
constexpr int kBytes = 65536;

static int backing(char value) {
  int id = -1;
  const int fd = memobj::new_backing(kBytes, &id, true);
  assert(fd >= 0 && id > 0);
  assert(pwrite(fd, &value, 1, 4096) == 1);
  assert(!memobj::snapshot::close_backing(fd));
  return id;
}

static char payload(int id) {
  const int fd = memobj::fd_for(id, true);
  char value = '?';
  assert(fd >= 0 && pread(fd, &value, 1, 4096) == 1 && !memobj::snapshot::close_backing(fd));
  return value;
}

static void sweep() {
  shm::Hold hold(table.lock);
  memobj::collect();
}

static void drop_last(uint32_t name) {
  std::thread worker([=] { assert(!ipc::port_deallocate(name)); });
  worker.join();
}

// Old lookup followed by the same interleaving reads the replacement.
static void control() {
  const int id = backing('A');
  const auto name = memobj::port_for(id, true);
  uint64_t data = 0;
  assert(ipc::kobject_of(name, &data) == mig::Kobj::kMemEntry);
  drop_last(name);
  sweep();
  const int other = backing('B');
  assert(other == id && payload(memobj::entry_index(data)) == 'B');
  memobj::port_gone(other);
  sweep();
  assert(!table.used);
}

static void protected_lookup(bool subrange) {
  const int root = backing('A');
  const int id = subrange ? memobj::shared_view(root, 4096, 4096, true) : root;
  assert(id > 0);
  if (subrange) memobj::port_gone(root);
  const auto name = memobj::port_for(id, true);
  auto& entry = table.entries[id];
  assert(entry.ports == 1);
  {
    memobj::PortPin pin;
    {
      // The pin must never try to take the memory table lock under IPC.
      shm::Hold hold(table.lock);
      assert(ipc::pin_memory_entry(name, pin));
      assert(pin.data() == (static_cast<uint64_t>(id) | memobj::kEntryNoWrite));
      assert(!ipc::pin_memory_entry(name, pin) && entry.ports == 2);
      drop_last(name);
      assert(entry.ports == 1);
    }
    memobj::PortPin gone;
    assert(!ipc::pin_memory_entry(name, gone) && !gone.data());
    sweep();
    const int other = backing('B');
    assert(other != id && other != root);
    uint64_t index = memobj::entry_index(pin.data()), offset = 0, len = 0;
    memobj::Entry file{};
    assert(memobj::resolve_range(index, offset, 4096, len, file, false));
    assert(index == static_cast<uint64_t>(root) && offset == (subrange ? 4096 : 0));
    assert(payload(root) == 'A');
    memobj::port_gone(other);
  }
  assert(!entry.ports);
  sweep();
  assert(!table.used);
}

// A cached mapping can be stale even if its entry number looks valid.
static void cached_mapping(bool initial, bool replacement) {
  constexpr uint64_t lo = 0x100000000ull;
  int a = -1, b = -1;
  int fd = memobj::new_backing(kBytes, &a, initial);
  assert(fd >= 0 && !memobj::snapshot::close_backing(fd));
  {
    memobj::LocalGuard hold;
    assert(memobj::insert_slot_locked({lo, lo + kBytes, a, 0, PROT_READ, initial, !initial, initial}));
  }
  memobj::LocalMap stale{};
  assert(memobj::find_local_covering(lo, kBytes, &stale) && stale.generation);
  if (initial) {
    assert(memobj::retain_snapshot(stale));
    memobj::port_gone(a);
  } else {
    assert(memobj::shared_view(a, 0, kBytes, false, stale.generation) == a);
    memobj::port_gone(a);
  }
  std::thread other([&] {
    { memobj::LocalGuard hold; memobj::remove_overlap_locked(lo, lo + kBytes); }
    memobj::port_gone(a);
    sweep();
    int next = memobj::new_backing(kBytes, &b, replacement);
    assert(next >= 0 && !memobj::snapshot::close_backing(next));
  });
  other.join();
  assert(a == b && table.entries[b].generation != stale.generation);
  assert(!memobj::retain_snapshot(stale));
  assert(memobj::shared_view(a, 0, kBytes, false, stale.generation) == -1);
  assert(table.entries[b].ports == 1);
  memobj::port_gone(b);
  sweep();
  assert(!table.used);
}

static void inherited_backings() {
  namespace snap = memobj::snapshot;
  int pipes[2];
  assert(!pipe(pipes));
  int live = -1;
  const int fd = memobj::new_backing(kBytes, &live, true);
  assert(fd >= 0 && pwrite(fd, "A", 1, 0) == 1);
  auto* p = static_cast<char*>(mmap(nullptr, kBytes, PROT_READ, MAP_PRIVATE, fd, 0));
  assert(p != MAP_FAILED);
  for (int i = 0; i < 4; ++i) memobj::port_gone(backing('B'));
  snap::Retired retired;
  { shm::Hold h(table.lock); memobj::collect_snapshots_locked(retired); }
  assert(retired.count == 4 && snap::nfiles == 5);
  snap::before_fork();
  const auto child = fork();
  snap::after_fork(child == 0);
  assert(child >= 0);
  if (child == 0) {
    assert(!snap::nfiles && *p == 'A');
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    for (unsigned i = 0; i < retired.count; ++i)
      assert(fcntl(retired.fd[i], F_GETFD) == -1 && errno == EBADF);
    assert(write(pipes[1], p, 1) == 1);
    _exit(0);
  }
  int status = -1;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  char result = 0;
  assert(read(pipes[0], &result, 1) == 1 && result == 'A');
  assert(!close(pipes[0]) && !close(pipes[1]));
  assert(snap::nfiles == 5 && *p == 'A' && fcntl(fd, F_GETFD) >= 0);
  for (unsigned i = 0; i < retired.count; ++i) assert(fcntl(retired.fd[i], F_GETFD) >= 0);
  retired.finish();
  assert(!snap::close_backing(fd) && !snap::nfiles && !munmap(p, kBytes));
  memobj::port_gone(live);
  sweep();
  assert(!table.used);
}

static bool read_only_error(uint32_t name) {
  memobj::PortPin pin;
  if (!ipc::pin_memory_entry(name, pin)) return false;
  return memobj::entry_no_write(pin.data());
}

static void invalid_and_early_return() {
  const int id = backing('X');
  const auto name = memobj::port_for(id, true);
  auto& obj = table.entries[id];
  assert(read_only_error(name) && obj.ports == 1);
  auto* e = ipc::entry(name);
  assert(e);
  ++e->port_gen;
  assert(!read_only_error(name) && obj.ports == 1);
  --e->port_gen;
  e->send_urefs = 0;
  assert(!read_only_error(name) && obj.ports == 1);
  e->send_urefs = 1;
  const auto different = ipc::kobject_port(mig::Kobj::kProcessorSet, id);
  assert(!read_only_error(different) && obj.ports == 1);
  assert(!ipc::port_deallocate(different));
  assert(!ipc::port_deallocate(name));
  sweep();
  assert(!table.used);
}

int main() {
  static_assert(!std::is_copy_constructible_v<memobj::PortPin> && !std::is_move_constructible_v<memobj::PortPin>);
  assert(mkdtemp(scratch));
  ipc::g = &space;
  ipc::g_names_all = names;
  ipc::g_rev_all = reverse;
  ipc::g_task = 0;
  space.task_hi = 1;
  space.port_hi = 1;
  space.tasks[0].used = true;
  memobj::g = &table;
  control();
  protected_lookup(false);
  protected_lookup(true);
  invalid_and_early_return();
  for (bool original : {false, true})
    for (bool next : {false, true}) cached_mapping(original, next);
  inherited_backings();
  assert(!memobj::snapshot::nfiles);
  assert(!rmdir(scratch));
  puts("PASS reproduced unpinned reuse, retained root and view, invalid rights, stale mapping, fork cleanup and last-right release");
}
