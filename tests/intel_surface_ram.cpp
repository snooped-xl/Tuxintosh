// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_surface_ram.cpp -o build/host/intel-surface-ram
// Host-only regression: a synthetic GPU socket replies with one sparse memfd.
// Exercise the production request, mapping, lookup and release code, with no guest.
#include "../kernel/gpu.cpp"
#include "../kernel/iosurface.cpp"

#include <cassert>
#include <cstdarg>
#include <cstdlib>
#include <sys/resource.h>
#include <sys/wait.h>

namespace idroid {
char g_exe_path[1024] = "surface-test";
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
namespace shm {
void Lock::lock() { assert(!s_.exchange(1)); }
void Lock::unlock() { assert(s_.exchange(0)); }
}  // namespace shm
namespace path { const char* shm_dir() { std::abort(); } }
namespace vm {
static bool deny;
uint64_t allocate(uint64_t n, uint64_t, uint64_t) {
  if (deny) return 0;
  void* p = mmap(nullptr, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  return reinterpret_cast<uint64_t>(p);
}
void release(uint64_t a, uint64_t n) { assert(!munmap(reinterpret_cast<void*>(a), n)); }
}  // namespace vm
namespace ipc {
uint32_t kobject_port(mig::Kobj, uint64_t data) { return static_cast<uint32_t>(data); }
mig::Kobj kobject_of(uint32_t name, uint64_t* data) { *data = name; return mig::Kobj::kIoSurface; }
}  // namespace ipc
}  // namespace idroid

using namespace idroid;
namespace gl = idroid::gpulink;
constexpr uint64_t kBytes = 4 << 20;

int backing(const char* name) {
  int fd = memfd_create(name, MFD_CLOEXEC);
  assert(fd >= 0 && !ftruncate(fd, kBytes));
  return fd;
}

void serve(int sock, int ram) {
  alarm(20);  // do not leave a mock host behind if an assertion in the parent fails
  int n = 0;
  for (;;) {
    int peer = accept(sock, nullptr, nullptr);
    assert(peer >= 0);
    gl::Request rq{};
    auto size = recv(peer, &rq, sizeof rq, 0);
    if (size == 0) { assert(n >= 5); _exit(0); }
    assert(size == sizeof rq && rq.magic == gl::kMagic && rq.op == gl::kSurfaceRam);
    if (!n++) { close(peer); continue; }  // temporary connection loss, not a permanent refusal
    gl::Reply rp{};
    rp.scalars_out = 1;
    rp.out[0] = kBytes;
    alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof ram)]{};
    msghdr msg{};
    iovec part{&rp, sizeof rp};
    msg.msg_iov = &part; msg.msg_iovlen = 1;
    msg.msg_control = ctl; msg.msg_controllen = sizeof ctl;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof ram);
    memcpy(CMSG_DATA(c), &ram, sizeof ram);
    assert(sendmsg(peer, &msg, MSG_NOSIGNAL) == sizeof rp);
    close(peer);
  }
}

void check_ram(int reference) {
  int fd = -1;
  uint64_t size = 0;
  assert(gpu::surface_ram(&fd, &size) && size == kBytes);
  assert(fd != gpu::g_ram_fd && fcntl(fd, F_GETFD) == FD_CLOEXEC);
  struct stat a{}, b{};
  assert(!fstat(reference, &a) && !fstat(fd, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
  close(fd);
}

void check_child(int reference) {
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  // A POSIX_SPAWN_CLOEXEC_DEFAULT action on an inherited low cache slot.
  for (int i = 3; i < 1024; ++i) if (i != reference) close(i);
  check_ram(reference);
  // Simulate an exec-in-place spawn reusing a descriptor, without fork reset.
  const int old = gpu::g_ram_fd;
  int foreign = backing("unrelated-file");
  assert(pwrite(foreign, "other", 5, 0) == 5);
  assert(dup2(foreign, old) == old);
  close(foreign);
  // This must map the original even though the new file has the same length.
  std::vector<uint8_t> result;
  std::vector<uint64_t> values;
  assert(!iosurface::method(34, {1}, "", nullptr, values, result));
  uint64_t pixels = 0;
  memcpy(&pixels, result.data(), 8);
  assert(!memcmp(reinterpret_cast<void*>(pixels), "pixel", 5));
  uint64_t timestamps;
  memcpy(&timestamps, result.data() + 0x10, 8);
  assert(reinterpret_cast<uint64_t*>(timestamps)[4] == 0x1020304050607080ull);
  char other[5];
  assert(pread(old, other, 5, 0) == 5 && !memcmp(other, "other", 5));
  close(old);
  check_ram(reference);
  close(gpu::g_ram_fd);
  check_ram(reference);
  _exit(0);
}

int main() {
  static iosurface::Table table{};
  iosurface::g = &table;
  table.next_id = 1;
  int ram = backing("surface-ram-test");
  int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  assert(listener >= 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  gpu::g_host = "@apfelkern-surface-test-" + std::to_string(getpid());
  memcpy(addr.sun_path, gpu::g_host.data(), gpu::g_host.size());
  addr.sun_path[0] = 0;
  assert(!bind(listener, reinterpret_cast<sockaddr*>(&addr), offsetof(sockaddr_un, sun_path)+gpu::g_host.size()));
  assert(!listen(listener, 4));
  const pid_t server = fork();
  assert(server >= 0);
  if (!server) serve(listener, ram);
  close(listener);
  uint64_t size = 0;
  assert(!gpu::surface_ram(nullptr, &size));
  check_ram(ram);

  iosurface::Props p{};
  p.width = 300; p.height = 150; p.bytes_per_row = 1280; p.bytes_per_element = 4;
  p.pixel_format = 0x42475241;
  std::vector<uint8_t> result;
  std::vector<uint64_t> values;
  assert(!iosurface::method(0, {}, "", &p, values, result));
  uint64_t pixels = 0;
  memcpy(&pixels, result.data(), 8);
  uint64_t timestamps;
  memcpy(&timestamps, result.data() + 0x10, 8);
  assert(timestamps >= pixels - vm::kPage && timestamps + 6 * 8 <= pixels);
  assert(!iosurface::method(33, {1, 4, 0x1020304050607080ull}, "", nullptr, values, result));
  assert(iosurface::method(33, {1, 5, 99}, "", nullptr, values, result) == iosurface::kIOReturnBadArgument);
  assert(iosurface::method(33, {2, 0, 99}, "", nullptr, values, result) == iosurface::kIOReturnNotFound);
  assert(!iosurface::method(45, {1, UINT64_MAX, 0xff00, 8765}, "", nullptr, values, result));
  assert(!iosurface::method(45, {1, 0xf, 0xab, 0}, "", nullptr, values, result));
  assert(reinterpret_cast<uint64_t*>(timestamps)[5] == 0xff0b);
  assert(reinterpret_cast<uint64_t*>(timestamps)[2] == 8765);
  memcpy(reinterpret_cast<void*>(pixels), "pixel", 5);
  for (bool low : {false, true}) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      if (low) {
        close(gpu::g_ram_fd);
        rlimit limit{};
        assert(!getrlimit(RLIMIT_NOFILE, &limit));
        limit.rlim_cur = 128;
        assert(!setrlimit(RLIMIT_NOFILE, &limit));
        check_ram(ram);
        assert(gpu::g_ram_fd < 128);
      }
      // The new image has no surface clients. A Mach port will reattach one.
      iosurface::reset();
      check_child(ram);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(!memcmp(reinterpret_cast<void*>(pixels), "pixel", 5));
  }
  // The parent also replaces the cache slot just before releasing the surface.
  // Hole punching must spare the unrelated file and zero subsequent mappings.
  int old = gpu::g_ram_fd;
  int other = backing("unrelated-release");
  assert(pwrite(other, "safe", 4, 0) == 4 && dup2(other, old) == old);
  close(other);
  iosurface::unhold(1);
  assert(!table.s[0].used);
  char buf[5]{};
  assert(pread(old, buf, 4, 0) == 4 && !memcmp(buf, "safe", 4));
  close(old);
  for (int n=0; n<200; ++n) {
    assert(!iosurface::method(0, {}, "", &p, values, result));
    memcpy(&pixels, result.data(), 8);
    assert(!memcmp(reinterpret_cast<void*>(pixels), "\0\0\0\0\0", 5));
    memcpy(reinterpret_cast<void*>(pixels), "pixel", 5);
    iosurface::unhold(n+2);
    assert(!table.s[0].used && iosurface::g_local.empty());
  }
  // With no spare descriptor for zeroing, hold the range back and clear it
  // before reusing it once a descriptor is available again.
  assert(!iosurface::method(0, {}, "", &p, values, result));
  memcpy(&pixels, result.data(), 8);
  memcpy(reinterpret_cast<void*>(pixels), "stale", 5);
  rlimit saved{};
  assert(!getrlimit(RLIMIT_NOFILE, &saved));
  rlimit empty = saved;
  empty.rlim_cur = 3;
  assert(!setrlimit(RLIMIT_NOFILE, &empty));
  iosurface::unhold(202);
  assert(table.s[0].used && table.s[0].dying && table.pending_clears == 1);
  assert(!setrlimit(RLIMIT_NOFILE, &saved));
  assert(!iosurface::method(0, {}, "", &p, values, result));
  assert(table.pending_clears == 0 && table.s[0].id == 203 && !table.s[0].dying);
  memcpy(&pixels, result.data(), 8);
  assert(!memcmp(reinterpret_cast<void*>(pixels), "\0\0\0\0\0", 5));
  iosurface::unhold(203);
  // A one-page IOSurface must hold all six state words without touching
  // the first or last pixel, or addressing bytes after the allocation.
  p.width = 16; p.height = 16; p.bytes_per_row = 128;
  assert(!iosurface::method(0, {}, "", &p, values, result));
  memcpy(&pixels, result.data(), 8);
  memcpy(&timestamps, result.data() + 0x10, 8);
  assert(timestamps >= pixels - vm::kPage && timestamps + 6 * 8 <= pixels);
  memset(reinterpret_cast<void*>(timestamps), 0xab, 6 * 8);
  for (size_t i = 0; i < vm::kPage; ++i) assert(!reinterpret_cast<uint8_t*>(pixels)[i]);
  iosurface::unhold(204);
  vm::deny = true;
  assert(iosurface::method(0, {}, "", &p, values, result) == iosurface::kIOReturnNoMemory);
  assert(!table.s[0].used && iosurface::g_local.empty());
  int stop = gpu::dial();
  assert(stop >= 0);
  close(stop);
  int status;
  assert(waitpid(server, &status, 0) == server && WIFEXITED(status) && !WEXITSTATUS(status));
  puts("IOSurface: spawn, exec replacement, low limits, cross-process lookup and reclaim passed");
}
