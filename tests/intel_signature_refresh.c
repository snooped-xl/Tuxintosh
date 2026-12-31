// SPDX-License-Identifier: GPL-3.0-or-later
// In a disposable x86_64 macOS guest, build this file twice with -DGENERATION=1
// and -DGENERATION=2. Ad-hoc sign both binaries. Run /path/one /path/two.
// No installed apps are used. The only replacements are in a fresh temp directory.
#include <copyfile.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GENERATION
#define GENERATION 1
#endif

extern int csops(pid_t, unsigned int, void *, size_t);
enum { kCDHash = 5 };
struct report { int generation; unsigned char hash[20]; };
struct child { pid_t pid; int fd; };

#define CHECK(x) do { if (!(x)) { \
  dprintf(2, "FAIL %d: %s (errno %d)\n", __LINE__, #x, errno); _exit(2); \
} } while (0)

static struct report read_hash(pid_t pid) {
  struct report r = {GENERATION, {0}};
  const unsigned char empty[20] = {0};
  CHECK(csops(pid, kCDHash, r.hash, sizeof r.hash) == 0);
  CHECK(memcmp(r.hash, empty, sizeof empty) != 0);
  return r;
}

static void helper(int fd) {
  pid_t target;
  while (read(fd, &target, sizeof target) == sizeof target && target >= 0) {
    struct report r = read_hash(target);
    CHECK(write(fd, &r, sizeof r) == sizeof r);
  }
  _exit(0);
}

static struct child start(const char *path) {
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  char number[24];
  snprintf(number, sizeof number, "%d", pair[1]);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    close(pair[0]);
    execl(path, path, "helper", number, (char *)NULL);
    _exit(3);
  }
  close(pair[1]);
  return (struct child){pid, pair[0]};
}

static struct report query(struct child child, int generation, pid_t target) {
  struct report r;
  CHECK(write(child.fd, &target, sizeof target) == sizeof target);
  CHECK(read(child.fd, &r, sizeof r) == sizeof r);
  CHECK(r.generation == generation);
  return r;
}

static void stop(struct child child) {
  int status;
  pid_t end = -1;
  CHECK(write(child.fd, &end, sizeof end) == sizeof end);
  close(child.fd);
  CHECK(waitpid(child.pid, &status, 0) == child.pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int differs(const char *test, struct report got, struct report expected) {
  if (!memcmp(got.hash, expected.hash, sizeof got.hash)) return 0;
  fprintf(stderr, "FAIL %s: CDHash differs from reference\n", test);
  return 1;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "helper")) helper(atoi(argv[2]));
  CHECK(argc == 2 && argv[0][0] == '/' && argv[1][0] == '/');
  char dir[] = "/private/tmp/identity.XXXXXX", path[128], replacement[128];
  CHECK(mkdtemp(dir) != NULL);
  snprintf(path, sizeof path, "%s/current", dir);
  snprintf(replacement, sizeof replacement, "%s/new", dir);
  CHECK(copyfile(argv[0], path, NULL, COPYFILE_DATA | COPYFILE_EXCL) == 0);
  CHECK(copyfile(argv[1], replacement, NULL, COPYFILE_DATA | COPYFILE_EXCL) == 0);
  CHECK(chmod(path, 0755) == 0 && chmod(replacement, 0755) == 0);

  // Simulate an updater that preserves timestamps even when a file changes.
  const struct timeval stamp[2] = {{1700000000, 0}, {1700000000, 0}};
  CHECK(utimes(path, stamp) == 0 && utimes(replacement, stamp) == 0);
  struct report first = read_hash(0);
  struct child reference = start(argv[1]);
  struct report second = query(reference, 2, 0);
  CHECK(memcmp(first.hash, second.hash, sizeof first.hash) != 0);

  struct child old = start(path);
  int failures = differs("old self", query(old, 1, 0), first);
  failures += differs("warm parent", read_hash(old.pid), first);
  CHECK(rename(replacement, path) == 0);
  // The new child inherits the parent's warm cache via fork before exec.
  struct child fresh = start(path);
  failures += differs("new self after exec", query(fresh, 2, 0), second);
  failures += differs("new PID in parent", read_hash(fresh.pid), second);
  failures += differs("old self after replacement", query(old, 1, 0), first);
  failures += differs("old PID after replacement", read_hash(old.pid), first);
  // This observer has never seen the target path until after replacement.
  failures += differs("old PID in cold observer", query(reference, 2, old.pid), first);
  failures += differs("new PID in cold observer", query(reference, 2, fresh.pid), second);
  stop(fresh);
  stop(reference);
  stop(old);
  CHECK(unlink(path) == 0 && rmdir(dir) == 0);
  if (!failures) puts("PASS same-path signed update, inherited cache and concurrent images");
  return failures != 0;
}
