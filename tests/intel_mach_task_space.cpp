// SPDX-License-Identifier: GPL-3.0-or-later
// Host-only regression for Mach port operations in another task's namespace.
// From the project root:
// c++ -std=c++20 -O1 -pthread -Ikernel -Ikernel/arch/x86_64 -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_mach_task_space.cpp kernel/shm.cpp -o build/host/intel-mach-task-space
#include "../kernel/ipc.cpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) { abort(); }
[[noreturn]] void fatal(const char*, ...) { abort(); }
namespace iosurface {
void port_gone(uint32_t) { abort(); }
void task_owner(int, int32_t) {}
void task_gone(int, int32_t) {}
}
namespace gpu { void event_port_gone(uint64_t) { abort(); } }
namespace proc {
int32_t self_pid() { return 1; }
int map_scan_pids(int32_t (&)[kMaxProcs], int32_t&) { return 0; }
}
namespace memobj {
void port_gone(uint64_t) { abort(); }
void task_gone(int) {}
}
}  // namespace idroid

using namespace idroid;

int main() {
  static_assert(ipc::kMaxTasks > 2);
  shm::init();
  ipc::init(101);
  const int me = ipc::current_task();
  const int child = ipc::task_create_for_spawn(102, me);
  assert(me == 0 && child == 1);

  // A send right to another task's task port resolves to that task. Ordinary
  // ports, dead names and absent task slots do not.
  uint32_t child_task = ipc::task_port_name(child, 102);
  assert(child_task);
  int resolved = -1;
  uint32_t refs = 99;
  assert(ipc::task_port_resolve(child_task, &resolved) == 0 && resolved == child);
  assert(ipc::task_port_resolve(ipc::kTaskName, &resolved) == 0 && resolved == me);
  assert(ipc::task_port_resolve(0, &resolved) == 4 && resolved == -1);
  assert(ipc::task_port_resolve(UINT32_MAX, &resolved) == 4);
  assert(ipc::task_port_resolve(child_task, nullptr) == 4);
  const uint32_t ordinary = ipc::port_allocate_in(me, 1);
  assert(ordinary && ipc::task_port_resolve(ordinary, &resolved) == 4);
  assert(!ipc::port_allocate_in(-1, 1));
  assert(!ipc::port_allocate_in(ipc::kMaxTasks, 1));
  assert(!ipc::port_allocate_in(child + 1, 1));  // unused task slot

  // A send right to another task's task port is an ordinary capability in this
  // task's space: mod_refs and deallocation release copies.
  assert(ipc::port_get_refs(me, child_task, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_mod_refs_in(me, child_task, 0, 1) == 0);
  assert(ipc::port_get_refs(me, child_task, 0, &refs) == 0 && refs == 2);
  assert(ipc::port_mod_refs_in(me, child_task, 0, -1) == 0);
  assert(ipc::port_deallocate_in(me, child_task) == 0);
  assert(ipc::entry_in(me, child_task) == nullptr);
  assert(ipc::task_port_resolve(child_task, &resolved) == 4);
  child_task = ipc::port_allocate_in(me, 1);  // unrelated ordinary port name
  assert(child_task && ipc::task_port_resolve(child_task, &resolved) == 4);
  assert(ipc::port_mod_refs_in(me, child_task, 1, -1) == 0);
  child_task = ipc::task_port_name(child, 102);
  assert(child_task && ipc::task_port_resolve(child_task, &resolved) == 0);

  // The fixed task-port name is pinned only inside its own task's namespace.
  assert(ipc::port_get_refs(child, ipc::kTaskName, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_deallocate_in(child, ipc::kTaskName) == 0);
  assert(ipc::port_mod_refs_in(child, ipc::kTaskName, 0, -1) == 0);
  assert(ipc::port_get_refs(child, ipc::kTaskName, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_mod_refs_in(child, ipc::kTaskName, 0, 2) == 0);
  assert(ipc::port_get_refs(child, ipc::kTaskName, 0, &refs) == 0 && refs == 3);
  assert(ipc::port_deallocate_in(child, ipc::kTaskName) == 0);
  assert(ipc::port_deallocate_in(child, ipc::kTaskName) == 0);
  assert(ipc::port_deallocate_in(child, ipc::kTaskName) == 0);
  assert(ipc::port_get_refs(child, ipc::kTaskName, 0, &refs) == 0 && refs == 1);
  assert(ipc::g->ports[ipc::entry_in(child, ipc::kTaskName)->port].srights == 2);

  // Port rights are allocated in the target task's namespace, not the caller's.
  const uint32_t remote = ipc::port_allocate_in(child, 1);
  assert(remote && ipc::entry_in(child, remote) && ipc::entry_in(child, remote)->recv);
  const uint32_t remote_id = ipc::entry_in(child, remote)->port;
  assert(!ipc::entry_in(me, remote) || ipc::entry_in(me, remote)->port != remote_id);
  const uint32_t remote_set = ipc::port_allocate_in(child, 3);
  assert(remote_set && ipc::entry_in(child, remote_set) && ipc::entry_in(child, remote_set)->pset);
  const uint32_t remote_dead = ipc::port_allocate_in(child, 4);
  assert(remote_dead && ipc::entry_in(child, remote_dead) &&
         ipc::entry_in(child, remote_dead)->dead_urefs == 1);
  assert(!ipc::port_allocate_in(child, 2));

  // Insert/make/copy/modify/deallocate send and send-once rights in the target.
  assert(ipc::port_insert_right_in(child, remote, remote, 20) == 0);  // MAKE_SEND
  assert(ipc::port_get_refs(child, remote, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_insert_right_in(child, remote, remote, 21) == 0);  // MAKE_SEND_ONCE
  assert(ipc::port_get_refs(child, remote, 2, &refs) == 0 && refs == 1);
  assert(ipc::port_mod_refs_in(child, remote, 2, -1) == 0);
  assert(ipc::port_mod_refs_in(child, remote, 0, -1) == 0);
  assert(ipc::port_get_refs(child, remote, 0, &refs) == 0 && refs == 0);
  assert(ipc::port_insert_right_in(child, remote, remote, 19) == 17);  // no send right to copy

  // Extract MOVE_SEND from the target task: the right leaves it and appears in ours.
  assert(ipc::port_insert_right_in(child, remote, remote, 20) == 0);
  uint32_t name = 0, type = 0;
  assert(ipc::port_extract_right(child, remote, 17, &name, &type) == 0);
  assert(type == 17 && name);
  assert(ipc::entry_in(child, remote) && ipc::entry_in(child, remote)->send_urefs == 0);
  assert(ipc::entry_in(me, name) && ipc::entry_in(me, name)->port == remote_id &&
         ipc::entry_in(me, name)->send_urefs == 1);
  assert(ipc::port_deallocate_in(me, name) == 0);

  // COPY_SEND adds a right to the caller while keeping the target's right.
  assert(ipc::port_insert_right_in(child, remote, remote, 20) == 0);
  assert(ipc::port_extract_right(child, remote, 19, &name, &type) == 0);
  assert(type == 17 && name);
  assert(ipc::port_get_refs(child, remote, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_get_refs(me, name, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_deallocate_in(me, name) == 0);
  assert(ipc::port_mod_refs_in(child, remote, 0, -1) == 0);

  // MAKE_SEND creates a send right in the caller from the target's receive right.
  assert(ipc::port_extract_right(child, remote, 20, &name, &type) == 0);
  assert(type == 17 && name && ipc::entry_in(me, name)->send_urefs == 1);
  assert(ipc::port_deallocate_in(me, name) == 0);

  // MAKE_SEND_ONCE creates a send-once right in the caller and leaves the receive right.
  assert(ipc::port_extract_right(child, remote, 21, &name, &type) == 0);
  assert(type == 18 && name && ipc::entry_in(me, name)->sonce == 1);
  assert(ipc::port_deallocate_in(me, name) == 0);

  // MOVE_SEND_ONCE moves a send-once right out of the target.
  assert(ipc::port_insert_right_in(child, remote, remote, 21) == 0);
  assert(ipc::port_get_refs(child, remote, 2, &refs) == 0 && refs == 1);
  assert(ipc::port_extract_right(child, remote, 18, &name, &type) == 0);
  assert(type == 18 && name && ipc::entry_in(me, name)->sonce == 1);
  assert(ipc::port_get_refs(child, remote, 2, &refs) == 0 && refs == 0);
  assert(ipc::port_deallocate_in(me, name) == 0);

  // MOVE_RECEIVE moves the receive right into the caller and removes the target's name.
  const uint32_t moved = ipc::port_allocate_in(child, 1);
  assert(moved && ipc::port_get_refs(child, moved, 1, &refs) == 0 && refs == 1);
  assert(ipc::port_extract_right(child, moved, 16, &name, &type) == 0);
  assert(type == 16 && name);
  assert(ipc::entry_in(child, moved) == nullptr);
  assert(ipc::entry_in(me, name) && ipc::entry_in(me, name)->recv);
  assert(ipc::port_mod_refs_in(me, name, 1, -1) == 0);
  assert(ipc::entry_in(me, name) == nullptr);

  // Construct/destruct and dead-name cleanup in the target namespace.
  uint32_t flags = 0x10;  // MPO_INSERT_SEND_RIGHT
  const uint32_t constructed =
      ipc::port_construct_in(child, reinterpret_cast<uint64_t>(&flags), 0x1234);
  assert(constructed && ipc::entry_in(child, constructed)->recv &&
         ipc::entry_in(child, constructed)->send_urefs == 1);
  const uint32_t constructed_id = ipc::entry_in(child, constructed)->port;
  assert(ipc::g->ports[constructed_id].context == 0x1234);
  assert(ipc::port_destruct_in(child, constructed, -1, 0) == 0);
  assert(ipc::entry_in(child, constructed) == nullptr);
  assert(!ipc::g->ports[constructed_id].alive);
  assert(ipc::port_deallocate_in(child, remote_dead) == 0);
  assert(ipc::entry_in(child, remote_dead) == nullptr);

  // Transferring the target's fixed task-port name keeps that fixed name pinned.
  assert(ipc::port_get_refs(me, child_task, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_extract_right(child, ipc::kTaskName, 17, &name, &type) == 0);
  assert(type == 17 && name);
  assert(ipc::entry_in(child, ipc::kTaskName)->send_urefs == 1);
  assert(ipc::port_get_refs(me, name, 0, &refs) == 0 && refs == 2);
  assert(ipc::port_deallocate_in(me, name) == 0);
  assert(ipc::port_get_refs(me, child_task, 0, &refs) == 0 && refs == 1);

  // Existing current-task calls still use the caller's namespace.
  const uint32_t own = ipc::port_allocate(1);
  assert(own && ipc::entry_in(me, own)->recv);
  assert(!ipc::entry_in(child, own) ||
         ipc::entry_in(child, own)->port != ipc::entry_in(me, own)->port);
  assert(ipc::port_insert_right(own, own, 20) == 0);
  assert(ipc::port_get_refs(me, own, 0, &refs) == 0 && refs == 1);
  assert(ipc::port_mod_refs(own, 0, -1) == 0);
  assert(ipc::port_extract_right(me, own, 17, &name, &type) == 17);  // no send right left
  assert(ipc::port_destruct(own, -1, 0) == 0);
  assert(ipc::entry_in(me, own) == nullptr);

  // Invalid arguments leave outputs cleared and never touch an unrelated task.
  name = 0xdead;
  type = 0xbeef;
  assert(ipc::port_extract_right(child + 1, remote, 20, &name, &type) == 4);
  assert(name == 0 && type == 0);
  assert(ipc::port_extract_right(child, 0, 20, &name, &type) == 15);
  assert(ipc::port_extract_right(child, remote, 0, &name, &type) == 4);
  name = 0xdead;
  type = 0xbeef;
  assert(ipc::port_extract_right(child, remote, 22, &name, &type) == 4);
  assert(name == 0 && type == 0);
  assert(ipc::port_construct_in(child + 1, 0, 0) == 0);
  assert(ipc::port_destruct_in(child + 1, remote, -1, 0) == 4);
  assert(ipc::port_mod_refs_in(child + 1, remote, 0, 1) == 4);
  assert(ipc::port_deallocate_in(child + 1, remote) == 4);

  // Unknown names do not affect the receive right still in the target.
  assert(ipc::port_get_refs(child, remote, 1, &refs) == 0 && refs == 1);

  // Clean up both tasks; the destroyed child's task port can no longer resolve.
  assert(ipc::port_mod_refs_in(child, remote, 1, -1) == 0);
  assert(ipc::port_mod_refs_in(child, remote_set, 3, -1) == 0);
  assert(ipc::port_mod_refs_in(me, ordinary, 1, -1) == 0);
  ipc::task_destroy(child, 102);
  assert(ipc::task_port_resolve(child_task, &resolved) == 4);
  assert(ipc::port_deallocate_in(me, child_task) == 0);
  puts("PASS cross-task Mach port space operations and current-task controls");
  return 0;
}
