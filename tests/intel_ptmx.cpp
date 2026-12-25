// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: native Linux host-only test, no guest image.
// c++ -std=c++20 -O2 -Ikernel tests/intel_ptmx.cpp -o build/host/check-ptmx
// Run the ordinary test on Linux and in a bubblewrap --dev /dev namespace.
// In an isolated dummy /dev with a replaced alias, pass "reject".
#include "../kernel/darwin.cpp"
#include "../kernel/path.cpp"
#include "../kernel/arch/x86_64/authorized_open.h"
#include <cassert>
#include <sys/ioctl.h>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
bool is_log_file(int, const char*) { return false; }
}
namespace d = idroid::darwin;
namespace v = apfelkern::vfs;
int main(int argc, char** argv) {
  const bool reject = argc == 2 && !strcmp(argv[1], "reject");
  assert(argc == 1 || reject);
  d::g_macos_ssv = true;
  idroid::path::set_root("/empty-root");
  char host[idroid::path::kMax];
  assert(!idroid::path::resolve("/dev/ptmx", true, host) && !strcmp(host, "/dev/ptmx"));
  struct stat st{};
  assert(!lstat(host, &st));
  const bool alias = S_ISLNK(st.st_mode);
  const int flags = O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC;
  if (alias) {
    for (int extra : {O_NOFOLLOW, O_TRUNC, O_CREAT, O_EXCL}) {
      auto denied = v::open_file(host, flags | extra, 0600, 501, 20);
      assert(denied.fd == -1 && denied.error == d::ELOOP_);
    }
    auto link = v::open_file(host, O_PATH | O_NOFOLLOW, 0, 501, 20);
    assert(link.fd >= 0 && !fstat(link.fd, &st) && S_ISLNK(st.st_mode) && !close(link.fd));
  } else assert(S_ISCHR(st.st_mode) && st.st_rdev == makedev(5,2));
  auto r = v::open_file(host, flags, 0, 501, 20);
  if (reject) {
    assert(alias && r.fd == -1 && (r.error == d::ELOOP_ || r.error == d::ENXIO_ ||
                                   r.error == d::ENOTDIR_ || r.error == d::ENOENT_));
    puts("PASS rejected noncanonical ptmx target or wrong filesystem");
    return 0;
  }
  assert(!r.error && r.fd >= 0 && !fstat(r.fd, &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(5,2));
  int slave;
  assert((fcntl(r.fd, F_GETFD) & FD_CLOEXEC) && (fcntl(r.fd, F_GETFL) & O_NONBLOCK));
  int second = dup(r.fd);
  assert(second >= 0 && !close(r.fd) && isatty(second) && !ioctl(second, TIOCGPTN, &slave));
  assert(!close(second));
  if (!alias) {
    auto direct = v::open_file(host, flags | O_NOFOLLOW, 0, 501, 20);
    assert(direct.fd >= 0 && !close(direct.fd));
  }
  puts(alias ? "PASS devpts alias" : "PASS direct Linux PTY master");
}
