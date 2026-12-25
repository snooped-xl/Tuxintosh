// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: host-only TTY, accounting identity and revocation checks.
// c++ -std=c++20 -O2 -Ikernel tests/intel_session_accounting.cpp -o build/host/test-accounting
#include "../kernel/darwin.cpp"
#include "../kernel/path.cpp"
#include "../kernel/shm.cpp"
#include "../kernel/arch/x86_64/session_accounting.h"

#include <cassert>
#include <filesystem>
#include <sys/wait.h>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
[[noreturn]] void fatal(const char*, ...) { abort(); }
bool is_log_file(int, const char*) { return false; }
}
namespace fs = std::filesystem;
namespace a = apfelkern::accounting;

static void fixture(const fs::path& path, bool valid) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  assert(fd >= 0);
  char record[628] = "utmpx-1.00";
  record[296] = valid ? 10 : 0;
  assert(write(fd, record, sizeof record) == sizeof record && close(fd) == 0);
}

static bool closed(int fd) { return fcntl(fd, F_GETFD) == -1 && errno == EBADF; }

int main() {
  umask(0077);
  char temp[] = "./accounting-test-XXXXXX";
  assert(mkdtemp(temp));
  auto root = fs::canonical(temp);
  idroid::path::set_root(root.c_str());
  idroid::darwin::g_macos_ssv = true;
  auto db = root / "private/var/run/utmpx", sibling = root / "private/var/run/control";
  fs::create_directories(db.parent_path());
  fixture(db, true);
  fixture(sibling, true);
  idroid::shm::init();
  a::init();
  assert(a::binding && a::binding->bound);
  assert(a::creation_mode(db.c_str(), O_CREAT, 0664, 0) == 0600);
  assert(a::creation_mode(db.c_str(), O_CREAT, 0400, 0) == 0400);
  assert(a::creation_mode(db.c_str(), O_RDWR, 0664, 0) == 0664);
  assert(a::creation_mode(db.c_str(), O_CREAT, 0664, 501) == 0664);
  assert(a::creation_mode(sibling.c_str(), O_CREAT, 0664, 0) == 0664);
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  assert(master >= 0 && !grantpt(master) && !unlockpt(master));
  int tty = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC);
  assert(tty >= 0 && dup2(tty, STDIN_FILENO) == STDIN_FILENO && isatty(STDIN_FILENO));
  auto ask = [&](int flags = O_RDWR) { return a::open_ledger(db.c_str(), flags, 44, 501, 501); };
  // The real loader's measured-image result is the input to these checks.
  a::enter(false, 44, nullptr);
  assert(ask() < 0);
  char setting[] = "DYLD_LIBRARY_PATH=/tmp";
  char* env[] = {setting, nullptr};
  a::enter(true, 44, env);
  assert(ask() < 0);
  a::enter(true, 44, nullptr);
  for (int flags : {O_RDONLY, O_WRONLY, O_RDWR | O_TRUNC, O_RDWR | O_CREAT, O_RDWR | O_APPEND})
    assert(ask(flags) < 0);
  assert(a::open_ledger(db.c_str(), O_RDWR, 45, 501, 501) < 0);
  assert(a::open_ledger(db.c_str(), O_RDWR, 44, 501, 502) < 0);
  assert(a::open_ledger(sibling.c_str(), O_RDWR, 44, 501, 501) < 0);
  int fd = ask(), unrelated = open(sibling.c_str(), O_RDONLY | O_CLOEXEC);
  assert(fd >= 0 && unrelated >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
  int alias = fcntl(fd, F_DUPFD, 910);
  assert(alias >= 910 && fcntl(fd, F_SETFD, 0) == 0 && !fcntl(alias, F_GETFD));
  pid_t child = fork();
  assert(child != -1);
  if (!child) {
    assert(ask() < 0);
    a::reset();
    assert(closed(fd) && closed(alias) && !closed(unrelated) && ask() < 0);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && status == 0);
  assert(!closed(fd) && !closed(alias));
  a::reset();
  assert(closed(fd) && closed(alias) && !closed(unrelated) && ask() < 0);
  a::enter(true, 44, nullptr);
  auto saved = root / "saved";
  fs::rename(db, saved);
  fixture(db, true);
  assert(ask() < 0);
  fs::remove(db);
  fs::create_symlink(saved, db);
  assert(ask() < 0);
  fs::remove(db);
  fs::rename(saved, db);
  fs::create_hard_link(db, saved);
  assert(ask() < 0);
  fs::remove(saved);
  assert(!chmod(db.c_str(), 0666) && ask() < 0 && !chmod(db.c_str(), 0600));
  int bad = open(db.c_str(), O_WRONLY | O_NOFOLLOW);
  assert(bad >= 0 && pwrite(bad, "x", 1, 0) == 1 && close(bad) == 0 && ask() < 0);
  a::reset();
  close(unrelated);
  close(tty);
  close(master);
  fs::remove_all(root);
  puts("PASS bound TTY accounting and descriptor revocation");
}
