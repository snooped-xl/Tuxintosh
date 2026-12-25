// SPDX-License-Identifier: GPL-3.0-or-later
// Host only. From the project root:
// c++ -std=c++20 -O1 -pthread -Ikernel -Ikernel/arch/x86_64 -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_memobj_fork.cpp kernel/shm.cpp -o build/host/memobj-fork
// timeout 10s build/host/memobj-fork
#include "../kernel/proc.cpp"
#include <cassert>
#include <new>
#include <string>

// Stop immediately after process enumeration, just before the host maps read.
static void (*before_read)() = nullptr;
static int maps_reads;
static int scan_open(const char* file, int flags, mode_t mode = 0) {
  if (strncmp(file, "/proc/", 6) == 0 && strstr(file, "/maps")) {
    ++maps_reads;
    if (before_read) before_read();
  }
  return open(file, flags, mode);
}
#define open(...) scan_open(__VA_ARGS__)
#include "../kernel/memobj.cpp"
#undef open

static std::string scratch;
namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) { abort(); }
[[noreturn]] void fatal(const char*, ...) { abort(); }
namespace ipc { int32_t pid_of_task(int) { return -1; } }
namespace path { const char* shm_dir() { return scratch.c_str(); } }
}  // namespace idroid

using namespace idroid;
static proc::Table tasks;
static constexpr int kBytes = 65536;
static int channel[2], original;
static char* mapping;
static pid_t child;
static bool publish;

static int backing(int& id, bool immutable, char value) {
  const int fd = memobj::new_backing(kBytes, &id, immutable);
  assert(fd >= 0 && id > 0 && pwrite(fd, &value, 1, 0) == 1);
  return fd;
}

static void sweep() {
  shm::Hold hold(memobj::g->lock);
  memobj::collect();
}

static void new_child() {
  before_read = nullptr;
  auto& p = tasks.procs[1];
  {
    shm::Hold lock(tasks.lock);
    p.used = true;
    p.pid = tasks.next_pid++;
    p.host_pid = 0;
  }
  memobj::snapshot::before_fork();
  child = fork();
  memobj::snapshot::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    char byte;
    assert(read(channel[0], &byte, 1) == 1 && *mapping == 'A');
    const int fd = memobj::fd_for(original, true);
    assert(fd >= 0 && pread(fd, &byte, 1, 0) == 1 && !memobj::snapshot::close_backing(fd));
    _exit(byte == *mapping ? 0 : 42);
  }
  if (publish) {
    shm::Hold lock(tasks.lock);
    p.host_pid = child;
  }
  assert(!munmap(mapping, kBytes));  // the child alone has the mapping
}

static bool inherited(bool immutable, bool remote, bool publish_pid) {
  const int fd = backing(original, immutable, 'A');
  mapping = static_cast<char*>(mmap(nullptr, kBytes, PROT_READ, immutable ? MAP_PRIVATE : MAP_SHARED, fd, 0));
  assert(mapping != MAP_FAILED && !memobj::snapshot::close_backing(fd));
  if (remote) {
    uint64_t i = original, off = 0, len = 0;
    memobj::Entry file{};
    assert(memobj::resolve_range(i, off, kBytes, len, file, true));
    memobj::port_gone(i);
  }
  memobj::port_gone(original);
  assert(!pipe(channel));
  publish = publish_pid;
  before_read = new_child;
  sweep();
  assert(!before_read);
  int next;
  assert(!memobj::snapshot::close_backing(backing(next, true, 'B')));
  assert(write(channel[1], "Y", 1) == 1);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
  assert(!close(channel[0]) && !close(channel[1]));
  tasks.procs[1].used = false;
  memobj::port_gone(next);
  sweep();
  assert(!memobj::g->used);
  const bool ok = WEXITSTATUS(status) == 0 && next != original;
  printf("immutable=%d remote=%d published=%d child retained original=%d\n", immutable, remote, publish_pid, ok);
  return ok;
}

static void keep_creating() {
  // Each catch-up pass observes another birth. Use the same host maps
  // for these synthetic records so the test needs no further processes.
  shm::Hold lock(tasks.lock);
  auto& p = tasks.procs[1];
  p.used = true;
  p.host_pid = getpid();
  p.pid = tasks.next_pid++;
}

static bool deferred() {
  int id;
  assert(!memobj::snapshot::close_backing(backing(id, false, 'C')));
  memobj::port_gone(id);
  auto& p = tasks.procs[1];
  p.used = true;
  p.pid = tasks.next_pid++;
  p.host_pid = 0;  // child reservation already pending when the sweep starts
  sweep();
  const bool pending = memobj::g->entries[id].used && memobj::g->collect_at <= memobj::g->used + 64;
  p.used = false;
  before_read = keep_creating;
  maps_reads = 0;
  sweep();
  const bool bounded = memobj::g->entries[id].used && maps_reads > 0 && maps_reads <= 3;
  printf("deferred pending=%d bounded=%d reads=%d\n", pending, bounded, maps_reads);
  before_read = nullptr;
  p.used = false;
  sweep();
  assert(!memobj::g->used);
  return pending && bounded;
}

int main() {
  char parent[] = "./memobj-fork-XXXXXX";
  assert(mkdtemp(parent));
  scratch = std::string(parent) + "/.ikernel-shm";
  tasks.next_pid = 2;
  tasks.procs[0].pid = 1;
  tasks.procs[0].host_pid = getpid();
  tasks.procs[0].used = true;
  proc::g = &tasks;
  void* mem = mmap(nullptr, sizeof(memobj::Table), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memobj::g = new (mem) memobj::Table{};
  bool ok = inherited(false, false, true);
  ok &= inherited(true, false, true);
  ok &= inherited(true, true, true);
  ok &= inherited(false, false, false);
  ok &= deferred();
  assert(!memobj::snapshot::nfiles);
  assert(!munmap(mem, sizeof(memobj::Table)) && !rmdir(scratch.c_str()) && !rmdir(parent));
  return ok ? 0 : 1;
}
