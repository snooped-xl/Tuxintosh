// SPDX-License-Identifier: GPL-3.0-or-later
// Isolated Intel macOS guest only. A sandboxed process given a user container must not
// open its real home directory outside that container, while its container stays
// readable. Unsandboxed processes keep access to the home directory.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

extern int __mac_syscall(const char* policy, int call, void* arg);

#define CHECK(x) do { if (!(x)) { \
  dprintf(2, "FAIL %d: %s (errno %d)\n", __LINE__, #x, errno); _exit(2); \
} } while (0)

int main(void) {
  const struct passwd* pw = getpwuid(getuid());
  CHECK(pw && pw->pw_dir && pw->pw_dir[0] == '/');
  char home[1024], id[1024], container[1024], inside[1024], outside[1024];
  CHECK(snprintf(id, sizeof id, "%s/Library/Containers/io.tuxintosh.sandbox-test.%ld",
                 pw->pw_dir, (long)getpid()) < (int)sizeof id);
  CHECK(snprintf(container, sizeof container, "%s/Data", id) < (int)sizeof container);
  CHECK(snprintf(inside, sizeof inside, "%s/inside", container) < (int)sizeof inside);
  CHECK(snprintf(outside, sizeof outside, "%s/.sandbox-test-outside.%ld",
                 pw->pw_dir, (long)getpid()) < (int)sizeof outside);
  CHECK(mkdir(id, 0700) == 0 && mkdir(container, 0700) == 0);

  int fd = open(outside, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0 && write(fd, "outside", 7) == 7);
  close(fd);
  fd = open(inside, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0 && write(fd, "inside", 6) == 6);
  close(fd);

  // Control: before entering the sandbox, the home directory and both files are readable.
  DIR* dir = opendir(pw->pw_dir);
  CHECK(dir != NULL);
  closedir(dir);
  fd = open(outside, O_RDONLY);
  CHECK(fd >= 0);
  close(fd);

  // Enter a containerized sandbox: issue and consume the container extension, then apply
  // the profile. This is the state libsecinit establishes for an App Sandbox service.
  char token[0x4000];
  uint64_t issue[7] = {
      (uint64_t)(uintptr_t)"com.apple.sandbox.container", 0,
      (uint64_t)(uintptr_t)container, 0, (uint64_t)(uintptr_t)token,
      (uint64_t)getpid(), 0};
  CHECK(__mac_syscall("Sandbox", 5, issue) == 0);
  const size_t token_len = strlen(token) + 1;
  int64_t handle = 0;
  uint64_t consume[3] = {(uint64_t)(uintptr_t)token, token_len, (uint64_t)(uintptr_t)&handle};
  CHECK(__mac_syscall("Sandbox", 6, consume) == 0 && handle > 0);
  uint64_t apply[4] = {0, 0, 0, 0};
  CHECK(__mac_syscall("Sandbox", 0, apply) == 0);

  // Regression: the real home and its files are outside the container.
  errno = 0;
  CHECK(opendir(pw->pw_dir) == NULL && errno == EACCES);
  errno = 0;
  CHECK(open(pw->pw_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC) < 0 && errno == EACCES);
  errno = 0;
  CHECK(open(outside, O_RDONLY) < 0 && errno == EACCES);

  // Control: the process can still read and write its own container, and can read the
  // shared real-home resources that application.sb allows (locale, fonts).
  fd = open(inside, O_RDONLY);
  CHECK(fd >= 0);
  char data[8] = {};
  CHECK(read(fd, data, sizeof data) == 6 && !memcmp(data, "inside", 6));
  close(fd);
  fd = open(inside, O_WRONLY | O_TRUNC);
  CHECK(fd >= 0 && write(fd, "inside", 6) == 6);
  close(fd);
  fd = open("/Users/darwin/.CFUserTextEncoding", O_RDONLY);
  CHECK(fd >= 0);
  close(fd);
  errno = 0;
  CHECK(open("/Users/darwin/.CFUserTextEncoding", O_WRONLY) < 0 && errno == EACCES);

  CHECK(unlink(inside) == 0 && unlink(outside) == 0);
  CHECK(rmdir(container) == 0 && rmdir(id) == 0);
  puts("PASS sandbox container confinement and controls");
  return 0;
}
