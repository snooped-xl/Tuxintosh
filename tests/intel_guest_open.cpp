// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: c++ -std=c++20 -O2 -pthread -Ikernel tests/intel_guest_open.cpp -o build/host/check-guest-open
// Host-only. All fixtures live in a temporary directory beneath the working directory.
#include "../kernel/darwin.cpp"
#include "../kernel/path.cpp"
#include "../kernel/arch/x86_64/authorized_open.h"

#include <barrier>
#include <cassert>
#include <filesystem>
#include <thread>
#include <sys/mman.h>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
int protected_log = -1;
bool is_log_file(int fd, const char*) {
  struct stat a{}, b{};
  return protected_log >= 0 && !fstat(protected_log, &a) && !fstat(fd, &b) &&
         a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
}
namespace fs = std::filesystem;
namespace d = idroid::darwin;
namespace v = apfelkern::vfs;

static void fixture(const fs::path& path, mode_t mode = 0600) {
  int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW, mode);
  assert(fd >= 0 && write(fd, "sample", 6) == 6 && !close(fd));
}

static void metadata(const fs::path& path, unsigned uid, unsigned gid, mode_t mode, off_t size = 6) {
  struct stat st{};
  assert(!stat(path.c_str(), &st));
  d::apply_guest_mode(st, path.c_str(), -1);
  assert(st.st_uid == uid && st.st_gid == gid && (st.st_mode & 07777) == mode && st.st_size == size);
  if (size == 6) {
    char bytes[6];
    int fd = open(path.c_str(), O_RDONLY);
    assert(fd >= 0 && read(fd, bytes, 6) == 6 && !memcmp(bytes, "sample", 6) && !close(fd));
  }
}

static void check(const fs::path& path, int flags, int error = 0, mode_t mode = 0,
                  unsigned uid = 501, unsigned gid = 20) {
  auto r = v::open_file(path.c_str(), flags | O_CLOEXEC, mode, uid, gid);
  if (r.error != error) fprintf(stderr, "%s %#x uid %u error %d expected %d\n",
                                path.c_str(), flags, uid, r.error, error);
  assert(r.error == error && (r.fd >= 0) == !error);
  if (!error) {
    assert(fcntl(r.fd, F_GETFD) == FD_CLOEXEC);
    assert(!close(r.fd));
  }
}

static void races(const fs::path& path) {
  for (int i = 0; i < 100; ++i) {
    std::barrier ready(2);
    const int flags = O_CREAT | O_RDWR | ((i & 1) ? O_EXCL : 0);
    v::Result result[2];
    auto run = [&](unsigned k) {
      ready.arrive_and_wait();
      result[k] = v::open_file(path.c_str(), flags, 0600, 501 + k, 20);
    };
    std::thread a(run, 0), b(run, 1);
    a.join();
    b.join();
    assert((result[0].fd >= 0) != (result[1].fd >= 0));
    unsigned winner = result[0].fd >= 0 ? 0 : 1;
    assert(!result[winner].error && !close(result[winner].fd));
    assert(result[1 - winner].error == ((i & 1) ? d::EEXIST_ : d::EACCES_));
    metadata(path, 501 + winner, 20, 0600, 0);
    assert(!unlink(path.c_str()));
  }
}

int main() {
  umask(0);
  char temp[] = "./guest-open-XXXXXX";
  assert(mkdtemp(temp));
  auto root = fs::canonical(temp);
  idroid::path::set_root(root.c_str());
  d::g_macos_ssv = true;
  auto library = root / "Library", home = root / "Users/darwin";
  assert(!mkdir(library.c_str(), 0755));
  fs::create_directories(home);
  const auto priv = library / "private", shared = library / "shared";
  fixture(priv);
  fixture(shared, 0644);
  for (int flags : {O_RDONLY, O_WRONLY, O_RDWR, O_WRONLY | O_APPEND, O_RDONLY | O_CREAT,
                    O_RDWR | O_TRUNC, O_TRUNC | O_CREAT | O_WRONLY})
    check(priv, flags, d::EACCES_);
  metadata(priv, 0, 0, 0600);
  check(priv, O_RDONLY, 0, 0, 0, 0);
  check(shared, O_RDONLY | O_CREAT, 0, 0000);
  check(shared, O_WRONLY | O_TRUNC, d::EACCES_);
  check(shared, O_RDONLY | O_TRUNC, d::EINVAL_);
  metadata(shared, 0, 0, 0644);
  check(library / "forbidden", O_CREAT | O_WRONLY, d::EACCES_, 0666);
  assert(!fs::exists(library / "forbidden"));
  check(library, O_RDONLY | O_DIRECTORY);
  check(home, O_RDONLY | O_CREAT, d::EISDIR_);
  auto group = library / "group";
  fixture(group, 0640);
  assert(!d::set_owner(group.c_str(), -1, 0, 20));
  check(group, O_RDONLY);
  check(group, O_RDWR, d::EACCES_);
  check(group, O_RDONLY, d::EACCES_, 0, 501, 21);
  assert(!d::set_owner(group.c_str(), -1, 501, 20));
  assert(!d::set_guest_mode(group.c_str(), -1, 0040));
  check(group, O_RDONLY, d::EACCES_);  // Owner bits take precedence over the group.
  check(group, O_RDONLY, 0, 0, 502, 20);
  auto event = v::open_file(priv.c_str(), O_PATH, 0, 501, 20);
  struct stat info{};
  char byte;
  assert(event.fd >= 0 && !fstat(event.fd, &info) &&
         read(event.fd, &byte, 1) == -1 && errno == EBADF && !close(event.fd));

  auto item = home / "item";
  umask(0077);
  check(item, O_CREAT | O_EXCL | O_WRONLY, 0, 0666);
  metadata(item, 501, 20, 0600, 0);
  check(item, O_CREAT | O_EXCL | O_RDWR, d::EEXIST_, 0000);
  check(item, O_CREAT | O_RDWR, 0, 0000);
  metadata(item, 501, 20, 0600, 0);
  auto narrow = home / "narrow";
  auto first = v::open_file(narrow.c_str(), O_CREAT | O_WRONLY, 0444, 501, 20);
  assert(first.fd >= 0 && write(first.fd, "sample", 6) == 6 && !close(first.fd));
  metadata(narrow, 501, 20, 0400);
  check(narrow, O_WRONLY | O_CREAT | O_TRUNC, d::EACCES_, 0666);
  check(narrow, O_RDONLY);
  metadata(narrow, 501, 20, 0400);
  umask(0);
  assert(!d::set_guest_mode(home.c_str(), -1, 0600));
  check(home / "no-search", O_CREAT | O_RDWR, d::EACCES_, 0600);
  assert(!d::set_guest_mode(home.c_str(), -1, 0500));
  check(home / "no-write", O_CREAT | O_RDWR, d::EACCES_, 0600);
  check(item, O_CREAT | O_RDWR, 0, 0000);
  assert(!d::set_guest_mode(home.c_str(), -1, 0700));

  auto link = home / "link";
  assert(!symlink(priv.c_str(), link.c_str()));
  check(link, O_WRONLY | O_TRUNC, d::ELOOP_, 0, 0, 0);
  check(link, O_WRONLY | O_CREAT | O_EXCL, d::EEXIST_, 0600);
  metadata(priv, 0, 0, 0600);
  auto swap = library / "swapped";
  int fd = open(priv.c_str(), O_WRONLY);
  assert(fd >= 0 && !rename(priv.c_str(), swap.c_str()));
  fixture(priv, 0666);
  auto stale = v::finish(priv.c_str(), fd, O_WRONLY | O_TRUNC, 0, false, 501, 20);
  assert(stale.fd == -1 && stale.error == d::EACCES_ && fcntl(fd, F_GETFD) == -1 && errno == EBADF);
  metadata(swap, 0, 0, 0600);
  metadata(priv, 0, 0, 0666);
  idroid::protected_log = open(priv.c_str(), O_RDONLY);
  assert(idroid::protected_log >= 0);
  check(priv, O_RDWR | O_TRUNC);
  metadata(priv, 0, 0, 0666);
  assert(!close(idroid::protected_log));
  idroid::protected_log = -1;
  check(priv, O_RDWR | O_TRUNC);
  metadata(priv, 0, 0, 0666, 0);

  for (auto dir : {root / "usr/local", root / "Applications/Example.app", root / "System/Library/Caches"}) {
    fs::create_directories(dir);
    auto file = dir / "data";
    fixture(file);
    assert(!d::set_owner(file.c_str(), -1, 501, 20));
    check(file, O_RDWR);
    assert(!d::set_guest_mode(file.c_str(), -1, 0000));
    check(file, O_RDONLY, d::EACCES_);
    metadata(file, 501, 20, 0000);
  }
  auto sealed = root / "System/sealed";
  fixture(sealed, 0666);
  check(sealed, O_WRONLY | O_TRUNC, d::EROFS_, 0, 0, 0);
  check(sealed, O_RDONLY);
  metadata(sealed, 0, 0, 0666);
  // Linux still controls the actual descriptor. An fd initially opened read-only
  // cannot be used to silently claim a successful truncation, even as guest root.
  auto locked = library / "locked";
  fixture(locked, 0444);
  if (geteuid()) check(locked, O_TRUNC | O_WRONLY, d::EACCES_, 0, 0, 0);
  metadata(locked, 0, 0, 0444);
  int protected_fd = memfd_create("guest-open-synthetic", MFD_ALLOW_SEALING | MFD_CLOEXEC);
  assert(protected_fd >= 0 && write(protected_fd, "sample", 6) == 6 &&
         !fcntl(protected_fd, F_ADD_SEALS, F_SEAL_SHRINK));
  int saved_fd = dup(protected_fd);
  auto denied = v::finish(priv.c_str(), protected_fd, O_RDWR | O_TRUNC, 0, false, 0, 0);
  assert(denied.fd == -1 && denied.error == d::EPERM_ && saved_fd >= 0 &&
         !fstat(saved_fd, &info) && info.st_size == 6 && !close(saved_fd));
  assert(v::truncate_file(swap.c_str(), 1, 501, 20) == d::EACCES_);
  metadata(swap, 0, 0, 0600);
  assert(v::truncate_file(narrow.c_str(), 1, 501, 20) == d::EACCES_);
  metadata(narrow, 501, 20, 0400);
  assert(v::truncate_file(sealed.c_str(), 1, 0, 0) == d::EROFS_);
  metadata(sealed, 0, 0, 0666);
  assert(v::truncate_file(link.c_str(), 1, 0, 0) == d::ELOOP_);
  assert(v::truncate_file(home.c_str(), 1, 0, 0) == d::EISDIR_);
  assert(v::truncate_file(item.c_str(), -1, 501, 20) == d::EINVAL_);
  assert(v::truncate_file(item.c_str(), 3, 501, 20) == 0);
  metadata(item, 501, 20, 0600, 3);
  auto fifo = home / "never-open";
  assert(!mkfifo(fifo.c_str(), 0600) && v::truncate_file(fifo.c_str(), 1, 501, 20) == d::EINVAL_);
  idroid::protected_log = open(swap.c_str(), O_RDONLY);
  assert(idroid::protected_log >= 0 && !v::truncate_file(swap.c_str(), 1, 0, 0));
  metadata(swap, 0, 0, 0600);
  assert(!close(idroid::protected_log));
  idroid::protected_log = -1;
  assert(!v::truncate_file(swap.c_str(), 1, 0, 0));
  metadata(swap, 0, 0, 0600, 1);
  puts("PASS path truncate, denied permissions, seals, links, FIFO, log and size");
  auto dir = root / "race";
  assert(!mkdir(dir.c_str(), 0777));
  races(dir / "contended");
  fs::remove_all(root);
  puts("PASS guest open, credentials, modes, seal, descriptor, truncate, 100 create races");
}
