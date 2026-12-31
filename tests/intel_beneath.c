// SPDX-License-Identifier: GPL-3.0-or-later
// Intel macOS guest: cc -Wall -Wextra -Werror intel_beneath.c -o intel_beneath
// Darwin utimensat uses setattrlistat with FSOPT_RESOLVE_BENEATH, as in cp -p.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); \
  goto cleanup; \
} } while (0)

int main(void) {
  char path[] = "/private/tmp/tux-beneath.XXXXXX", absolute[256];
  const struct timespec t[] = {{1520000000, 111222333}, {1530000000, 444555666}};
  const int flags = AT_RESOLVE_BENEATH | AT_SYMLINK_NOFOLLOW;
  struct stat st, before;
  int fd = -1, result = 1;
  if (!mkdtemp(path) || chdir(path)) return 1;
  CHECK(!mkdir("base", 0700) && !mkdir("base/child", 0700) && !mkdir("outside", 0700));
  CHECK(!symlink("../outside", "base/link") && !symlink("child", "base/inside"));
  CHECK(!stat("outside", &before));
  fd = open("base", O_RDONLY | O_DIRECTORY);
  CHECK(fd >= 0);
  CHECK(!utimensat(fd, "child", t, flags));
  CHECK(!stat("base/child", &st) && st.st_mtimespec.tv_sec == t[1].tv_sec &&
        st.st_mtimespec.tv_nsec == t[1].tv_nsec);
  CHECK(!utimensat(fd, "inside", t, AT_RESOLVE_BENEATH));
  CHECK(!utimensat(AT_FDCWD, "base/link", t, flags));
  CHECK(!lstat("base/link", &st) && S_ISLNK(st.st_mode) && st.st_mtimespec.tv_sec == t[1].tv_sec);
  snprintf(absolute, sizeof absolute, "%s/outside", path);
  CHECK(utimensat(fd, absolute, t, flags) == -1);
  CHECK(utimensat(fd, "../outside", t, flags) == -1);
  CHECK(utimensat(fd, "link", t, AT_RESOLVE_BENEATH) == -1);
  CHECK(utimensat(fd, "link/.", t, flags) == -1);
  CHECK(utimensat(-1, "child", t, flags) == -1 && errno == EBADF);
  CHECK(!stat("outside", &st) && st.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
        st.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec);
  puts("PASS scoped timestamps, cwd, symlinks and directory boundaries");
  result = 0;
cleanup:
  if (fd >= 0) close(fd);
  unlink("base/link");
  unlink("base/inside");
  rmdir("base/child");
  rmdir("outside");
  rmdir("base");
  chdir("/");
  rmdir(path);
  return result;
}
