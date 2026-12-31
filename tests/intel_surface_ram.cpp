// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_surface_ram.cpp -o build/host/intel-surface-ram
// Host-only regression: a synthetic GPU socket replies with one sparse memfd.
// Exercise the production request, mapping, lookup and release code, with no guest.
#include "../kernel/gpu.cpp"
#include "../kernel/iosurface.cpp"
#include "../kernel/gl_drawable.h"

#include <cassert>
#include <cstdarg>
#include <cstdlib>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>

namespace idroid {
bool retiring_on_exec(){return false;}
static int task_slot;
namespace proc { int32_t self_pid() { return getpid(); } }
namespace ipc { int current_task() { return task_slot; } }
namespace shm {
void* alloc(size_t n) { return calloc(1,n); }
void free(void* p) { ::free(p); }
}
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

static void send_ram_reply(int peer, int ram, unsigned count = 1) {
  int files[] = {ram, ram, ram};
  assert(count <= 3);
  gl::Reply rp{};
  rp.scalars_out = 1;
  rp.out[0] = kBytes;
  alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof files)]{};
  msghdr msg{};
  iovec part{&rp, sizeof rp};
  msg.msg_iov = &part; msg.msg_iovlen = 1;
  msg.msg_control = ctl; msg.msg_controllen = CMSG_SPACE(count * sizeof(int));
  cmsghdr* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(count * sizeof(int));
  memcpy(CMSG_DATA(c), files, count * sizeof(int));
  assert(sendmsg(peer, &msg, MSG_NOSIGNAL) == sizeof rp);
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
    send_ram_reply(peer, ram);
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

static void check_reply_fds() {
  // A second fd can fit in the padding of CMSG_SPACE(sizeof(int)). With
  // more fds, recvmsg installs a prefix before reporting MSG_CTRUNC.
  for (unsigned count : {1u, 2u, 3u}) {
    int pair[2], pipefd[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    assert(!pipe2(pipefd, O_NONBLOCK | O_CLOEXEC));
    send_ram_reply(pair[1], pipefd[1], count);
    close(pipefd[1]);

    gl::Request rq{};
    rq.magic = gl::kMagic;
    rq.op = gl::kSurfaceRam;
    gl::Reply rp{};
    std::vector<uint8_t> bytes;
    int received = -1;
    bool ok = gpu::exchange(pair[0], rq, nullptr, rp, bytes, &received);
    if (received >= 0) {
      assert(fcntl(received, F_GETFD) == FD_CLOEXEC);
      close(received);
    }
    char ch;
    assert(read(pipefd[0], &ch, 1) == 0);  // EOF only once every writer is closed
    assert(ok == (count == 1) && (received >= 0) == ok);
    close(pipefd[0]);
    close(pair[0]);
    close(pair[1]);
  }
}

static void check_display_fork() {
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
  gpu::g_display_fd = pair[0];
  const pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    gpu::reset_after_fork();
    assert(fcntl(pair[0], F_GETFD) == -1 && errno == EBADF);
    // A spawn file action can reuse the display socket's number before
    // the child's first swap. No deferred close may touch that new file.
    assert(dup2(pair[1], pair[0]) == pair[0]);
    gpu::g_host = "/dev/null/no-display";
    assert(!gpu::event_wait(1, 1, 1));
    assert(fcntl(pair[0], F_GETFD) >= 0);
    _exit(0);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(send(pair[1], "x", 1, MSG_NOSIGNAL) == 1);
  char ch;
  assert(recv(pair[0], &ch, 1, MSG_DONTWAIT) == 1 && ch == 'x');
  close(pair[0]);
  close(pair[1]);
  gpu::g_display_fd = -1;
}

static void answer(int fd, int32_t result = 0) {
  gl::Reply reply{};
  reply.result = result;
  assert(send(fd, &reply, sizeof reply, MSG_NOSIGNAL) == sizeof reply);
}

static gl::Request request(int fd, gl::Op op) {
  gl::Request rq{};
  assert(recv(fd, &rq, sizeof rq, MSG_TRUNC) == sizeof rq);
  assert(rq.magic == gl::kMagic && rq.op == op);
  return rq;
}

static void check_surface_sync() {
  // Gate the GPU replies on the other end of each socket. No sleeps or
  // scheduling assumptions decide whether a release overlaps the call.
  alarm(10);
  int client[2], plain[2];
  assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, client));
  assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, plain));
  gpu::g_idle.push_back(client[0]);
  gpu::g_plain_pid = getpid();
  gpu::g_plain.push_back(plain[0]);
  for (bool drop_during_bind : {false, true}) {
    iosurface::Props props{};
    props.alloc_size = vm::kPage;
    uint32_t id;
    std::vector<uint8_t> bytes;
    assert(!iosurface::create(props, id, &bytes));
    uint64_t base;
    memcpy(&base, bytes.data(), sizeof base);
    std::vector<uint64_t> out(5);
    const std::vector<uint64_t> in{base, vm::kPage, vm::kPage, 1, id, 1};
    // Only the kernel can supply the two extra host-side layout fields.
    auto extra = in;
    extra.resize(8);
    assert(gpu::host_method(gpu::kRgfxSelSurfaceBlock, extra, {}, 0, out, bytes) ==
           gpu::kIOReturnUnsupported);
    std::thread bind([&] {
      assert(!gpu::host_method(gpu::kRgfxSelSurfaceBlock, in, {}, 0, out, bytes));
    });
    auto rq = request(client[1], gl::kMethod);
    assert(rq.selector == gpu::kRgfxSelSurfaceBlock && rq.scalars_in == 8 && rq.in[4] == id);
    assert(rq.in[6] == vm::kPage && rq.in[7] == vm::kPage);
    if (drop_during_bind) {
      // The block can still be registered by the host until it replies.
      iosurface::unhold(id);
      assert(iosurface::find(id));
    }
    answer(client[1]);
    bind.join();
    if (drop_during_bind) {
      assert(iosurface::g->pending_acks == 1);
      answer(plain[1]);
      assert(iosurface::retry_retirement());
      assert(iosurface::g->pending_acks == 0);
    } else {
      // A lost connection must also drop the temporary hold.
      int lost[2];
      assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, lost));
      close(lost[1]);
      gpu::g_idle.push_back(lost[0]);
      assert(gpu::host_method(gpu::kRgfxSelSurfaceBlock, in, {}, 0, out, bytes) ==
             gpu::kIOReturnAborted);
      assert(iosurface::find(id)->refs == 1 && iosurface::g_local.front().refs == 1);

      uint32_t seed = 0;
      const uint64_t args[]{id, 0, reinterpret_cast<uint64_t>(&seed)};
      assert(!iosurface::trap(3, args) && seed == 2);
      answer(plain[1]);
      assert(!iosurface::trap(2, args) && seed == 2);
      assert(request(plain[1], gl::kSurfaceLock).in[0] == id);
      seed = 0;
      answer(plain[1], gpu::kIOReturnAborted);
      assert(iosurface::trap(2, args) == uint32_t(gpu::kIOReturnAborted) && !seed);
      assert(request(plain[1], gl::kSurfaceLock).in[0] == id);

      // A port keeps the backing alive while the local mapping disappears.
      std::vector<uint64_t> port(1);
      assert(!iosurface::method(35, {id, 0}, {}, nullptr, port, bytes));
      std::thread lock([&] {
        assert(iosurface::trap(2, args) == uint32_t(iosurface::kIOReturnNotFound));
      });
      assert(request(plain[1], gl::kSurfaceLock).in[0] == id);
      iosurface::unhold(id);
      assert(iosurface::g_local.empty());
      answer(plain[1]);
      lock.join();
      assert(!seed);
      answer(plain[1]);
      iosurface::port_gone(id);
    }
    assert(request(plain[1], gl::kSurfaceGone).in[0] == id);
    assert(!iosurface::find(id) && iosurface::g_local.empty());
  }
  gpu::g_idle.clear();
  gpu::g_plain.clear();
  for (int fd : {client[0], client[1], plain[0], plain[1]}) close(fd);
  alarm(0);
  puts("OK IOSurface lock failure, concurrent release, page registration and retirement");
}

static void check_scanout_slots() {
  // No host or graphics hardware. Occupy both connections on each head,
  // first with active requests, then with requests missing their deadlines.
  int peers[2][2]{};
  assert(!gpu::scanout_slot(1, 2));
  for (unsigned head : {0u, 1u}) {
    for (unsigned i : {0u, 1u}) {
      int pair[2];
      assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
      auto* slot = gpu::scanout_slot(10 + i, head);
      assert(slot);
      *slot = {pair[0], 10 + i, true};
      peers[head][i] = pair[1];
      assert(!gpu::scanout_slot(10 + i, head));
    }
    assert(!gpu::scanout_slot(12, head));
    for (auto& slot : gpu::g_reads[head]) slot.busy = false;
    assert(!gpu::scanout_slot(12, head));
  }
  // Draining a late reply permits reuse only on that display. The same
  // stalled surface on that display must not tie up the newly freed slot.
  assert(send(peers[0][0], "x", 1, MSG_NOSIGNAL) == 1);
  assert(!gpu::scanout_slot(11, 0));
  assert(gpu::scanout_slot(12, 0));
  assert(!gpu::scanout_slot(12, 1));
  gpu::reset_reads();
  for (auto& pair : peers) for (int fd : pair) {
    char c;
    assert(recv(fd, &c, 1, MSG_DONTWAIT) == 0);
    close(fd);
  }
  puts("OK independent display read slots, late replies and connection cleanup");
}

#ifdef RGFX_GL_SURFACES_HPP_
static void check_gl_windows() {
  // Replay the client calls of a double-buffered core GL window. The mock IPC
  // above returns the IOSurface ID as its port name, using the real use counts.
  using namespace idroid::gl_drawable;
  assert(client(7) && client(32) && !client(4));
  assert(open(101, 32) && open(102, 7) && open(103, 7));
  std::vector<uint64_t> empty;
  std::vector<uint8_t> bytes;
  assert(!method(101, 7, {0x100b, 0x4024}, {}, empty, bytes));
  assert(!method(102, 2, {0, 0, 0, 0}, {}, empty, bytes));
  assert(!method(102, 3, {1, 0}, {}, empty, bytes));
  assert(method(101, 9, {2, 0}, "short", empty, bytes));
  auto shape = [&](uint16_t w, uint16_t h) {
    const uint16_t box[6] = {0, 0, 0, 0, w, h};
    assert(!method(101, 9, {2, 0}, {reinterpret_cast<const char*>(box), sizeof box}, empty, bytes));
  };
  auto bind_window = [&](uint64_t handle, uint32_t width) {
    RgfxGLSetSurface arg{};
    arg.mode = 0xc00;
    arg.surfaceId = 0x100b;
    arg.colorDepthMode = 4;
    std::vector<uint8_t> output(sizeof(RgfxGLConfigStatus));
    int32_t status = method(handle, 1, {}, {reinterpret_cast<const char*>(&arg), sizeof arg}, empty, output);
    if (!status) {
      RgfxGLConfigStatus config{};
      memcpy(&config, output.data(), sizeof config);
      assert(config.width == width && config.height == 64 && config.surfaceWidth == width);
    }
    return status;
  };
  auto lookup = [&](uint64_t handle, uint64_t index) {
    std::vector<uint64_t> port(1);
    if (method(handle, 5, {index}, {}, port, bytes)) return uint32_t{0};
    return static_cast<uint32_t>(port[0]);
  };
  shape(128, 64);
  vm::deny = true;
  assert(bind_window(102, 128) == iosurface::kIOReturnNoMemory);
  vm::deny = false;
  assert(!bind_window(102, 128) && !bind_window(103, 128));
  auto front = lookup(102, 0), back = lookup(103, 1);
  assert(front && back && front != back && !lookup(102, 123));
  auto shared = lookup(103, 0);
  assert(shared == front);
  iosurface::port_gone(shared);
  gl_drawable::close(102);
  shape(192, 64);
  assert(!bind_window(103, 192));
  auto resized = lookup(103, 0);
  assert(resized && resized != front && resized != back);
  gl_drawable::close(101);
  assert(!lookup(103, 0) && bind_window(103, 192));
  gl_drawable::close(103);
  for (auto id : {front, back, resized}) {
    // A compositor holding an exported right can finish an old frame.
    assert(iosurface::find(id) && iosurface::find(id)->p.width == (id == resized ? 192 : 128));
    iosurface::port_gone(id);
    assert(!iosurface::find(id));
  }
  assert(iosurface::g_local.empty() && registry.windows.empty() && registry.contexts.empty());
  puts("OpenGL: shared drawables, allocation retry, resize, port lifetime and close passed");
}
#endif

int main() {
  check_reply_fds();
  check_display_fork();
  check_scanout_slots();
  static iosurface::Table table{};
  iosurface::g = &table;
  iosurface::task_owner(0, getpid());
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
      idroid::task_slot = 1;
      iosurface::task_owner(1, getpid());
      iosurface::reset_after_fork(true);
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
#ifdef RGFX_GL_SURFACES_HPP_
  check_gl_windows();
#endif
  vm::deny = false;
  check_surface_sync();
  int stop = gpu::dial();
  assert(stop >= 0);
  close(stop);
  int status;
  assert(waitpid(server, &status, 0) == server && WIFEXITED(status) && !WEXITSTATUS(status));
  puts("IOSurface: spawn, exec replacement, low limits, cross-process lookup and reclaim passed");
}
