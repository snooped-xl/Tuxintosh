// SPDX-License-Identifier: GPL-3.0-or-later
// This test and the guest image stand-ins live in one temporary directory.
#include "../kernel/login_display.h"
#include <cassert>
#include <cstdio>

int main() {
  constexpr char guest[] = "/Library/Application Support/Apfelkern/loginwindow";
  auto check = [](const char* path, bool dual, char want) {
    int fd = idroid::loader::open_session_image(path, "original", dual);
    char byte;
    assert(fd >= 0 && read(fd, &byte, 1) == 1 && byte == want);
    int peer = idroid::loader::open_session_image(path, "original", dual, true);
    assert(peer >= 0 && (fcntl(peer, F_GETFL) & O_NONBLOCK));
    struct stat mapped{}, queried{};
    assert(!fstat(fd, &mapped) && !fstat(peer, &queried));
    assert(mapped.st_dev == queried.st_dev && mapped.st_ino == queried.st_ino);
    assert(!close(peer));
    assert(!close(fd));
  };
  check(guest, false, 'A');
  check(guest, true, 'B');
  int single = open("loginwindow-single", O_WRONLY | O_CREAT | O_EXCL, 0700);
  assert(single >= 0 && write(single, "S", 1) == 1 && !close(single));
  check(guest, false, 'S');
  check(guest, true, 'B');
  check("/Library/Application Support/Apfelkern/loginwindow-other", false, 'A');
  assert(!chmod("loginwindow-single", 0777));
  check(guest, false, 'A');
  assert(!unlink("loginwindow-single") && !symlink("loginwindow-dual", "loginwindow-single"));
  check(guest, false, 'A');
  check("/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow", true, 'A');
  check("/Library/Application Support/Apfelkern/loginwindow-other", true, 'A');
  assert(!rename("loginwindow-dual", "moved"));
  check(guest, true, 'A');
  assert(!symlink("moved", "loginwindow-dual"));
  check(guest, true, 'A');
  puts("PASS single and dual guest selection, unrelated executables, missing helper and symlink fallback");
}
