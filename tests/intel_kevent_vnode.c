// SPDX-License-Identifier: GPL-3.0-or-later
// Intel macOS guest regression for EVFILT_VNODE. Use a disposable /tmp.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(e) do { if (!(e)) { dprintf(2, "ERROR line %d %s errno %d\n", \
      __LINE__, #e, errno); _exit(2); } } while (0)

static int failures;
static void check(const char* name, int ok) {
  dprintf(2, "%s %s\n", ok ? "PASS" : "FAIL", name);
  if (!ok) ++failures;
}

static void watch(int q, int fd, int flags, unsigned notes, uintptr_t cookie) {
  struct kevent e;
  EV_SET(&e, fd, EVFILT_VNODE, flags, notes, 0, (void*)cookie);
  REQUIRE(kevent(q, &e, 1, NULL, 0, NULL) == 0);
}

static int ready(int q, int ms) {
  struct pollfd pfd = {q, POLLIN, 0};
  int n = poll(&pfd, 1, ms);
  REQUIRE(n == 0 || (n == 1 && pfd.revents == POLLIN));
  return n;
}

static int take(int q, int fd, unsigned notes, uintptr_t cookie, int ms) {
  struct timespec timeout = {ms / 1000, (ms % 1000) * 1000000};
  struct kevent e;
  int n = kevent(q, NULL, 0, &e, 1, &timeout);
  if (n != 1) return 0;
  if ((e.flags & EV_ERROR) || e.filter != EVFILT_VNODE || e.ident != (uintptr_t)fd ||
      e.fflags != notes || e.udata != (void*)cookie) {
    dprintf(2, "event fd %llu flags %#x notes %#x expected %#x\n",
            (unsigned long long)e.ident, e.flags, e.fflags, notes);
    return 0;
  }
  return 1;
}

static int quiet(int q) {
  struct kevent e;
  struct timespec zero = {0, 0};
  return !ready(q, 10) && kevent(q, NULL, 0, &e, 1, &zero) == 0;
}

int main(void) {
  char temp[] = "/tmp/vnode-XXXXXX";
  REQUIRE(mkdtemp(temp) && chdir(temp) == 0);
  int dir = open(".", O_EVTONLY | O_DIRECTORY);
  int q = kqueue(), q2 = kqueue();
  REQUIRE(dir >= 0 && q >= 0 && q2 >= 0);
  watch(q, dir, EV_ADD | EV_CLEAR, NOTE_WRITE, 1);
  int file = open("file", O_RDWR | O_CREAT | O_EXCL, 0600);
  REQUIRE(file >= 0);
  check("directory create and poll", ready(q, 300) && take(q, dir, NOTE_WRITE, 1, 0) && quiet(q));
  int copy = fcntl(file, F_DUPFD_CLOEXEC, 1100);
  REQUIRE(copy >= 1100);
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND, 2);
  watch(q2, copy, EV_ADD | EV_CLEAR, NOTE_EXTEND, 3);
  REQUIRE(write(file, "abc", 3) == 3);
  check("file write and extend", take(q, file, NOTE_WRITE | NOTE_EXTEND, 2, 300));
  check("same inode second queue and mask", take(q2, copy, NOTE_EXTEND, 3, 300));
  REQUIRE(pwrite(file, "x", 1, 0) == 1);
  check("overwrite without extension and no parent event", take(q, file, NOTE_WRITE, 2, 300) && quiet(q) && quiet(q2));
  REQUIRE(ftruncate(file, 1) == 0);
  check("truncate updates size", take(q, file, NOTE_WRITE, 2, 300) && quiet(q2));
  REQUIRE(ftruncate(file, 2) == 0);
  check("extend after truncation", take(q, file, NOTE_WRITE | NOTE_EXTEND, 2, 300) && take(q2, copy, NOTE_EXTEND, 3, 300));
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 4);
  REQUIRE(fchmod(file, 0640) == 0);
  check("attributes and replacement mask", take(q, file, NOTE_ATTRIB, 4, 300) && quiet(q2));
  watch(q, dir, EV_DELETE, 0, 0);
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_LINK, 5);
  REQUIRE(link("file", "hard") == 0);
  check("hard link", take(q, file, NOTE_LINK, 5, 300));
  REQUIRE(unlink("hard") == 0);
  check("link count decrease", take(q, file, NOTE_LINK, 5, 300));
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_RENAME | NOTE_DELETE, 6);
  REQUIRE(rename("file", "moved") == 0);
  check("rename", take(q, file, NOTE_RENAME, 6, 300) && quiet(q2));
  REQUIRE(unlink("moved") == 0);
  check("unlink while still open", take(q, file, NOTE_DELETE, 6, 300) && quiet(q));
  REQUIRE(close(file) == 0 && close(copy) == 0);

  file = open("second", O_RDWR | O_CREAT | O_EXCL, 0600);
  REQUIRE(file >= 0);
  watch(q, file, EV_ADD | EV_CLEAR | EV_DISABLE | EV_DISPATCH, NOTE_WRITE, 7);
  REQUIRE(write(file, "x", 1) == 1);
  check("disabled watch stays quiet", quiet(q));
  watch(q, file, EV_ENABLE, 0, 0);
  check("re-enable retains changes", take(q, file, NOTE_WRITE, 7, 300));
  REQUIRE(write(file, "y", 1) == 1);
  check("dispatch disables again", quiet(q));
  watch(q, file, EV_ENABLE, 0, 0);
  check("dispatch re-enable", take(q, file, NOTE_WRITE, 7, 300));
  watch(q, file, EV_DELETE, 0, 0);
  watch(q, file, EV_ADD | EV_ONESHOT, NOTE_WRITE, 8);
  REQUIRE(write(file, "z", 1) == 1);
  check("oneshot", take(q, file, NOTE_WRITE, 8, 300));
  REQUIRE(write(file, "z", 1) == 1);
  check("oneshot gone", quiet(q));

  int original = dup(file);
  int other = open("other", O_RDWR | O_CREAT | O_EXCL, 0600);
  REQUIRE(original >= 0 && other >= 0);
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_WRITE, 9);
  REQUIRE(write(original, "z", 1) == 1);
  check("queued before replacement", ready(q, 300));
  REQUIRE(dup2(other, file) == file);
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_WRITE, 10);
  REQUIRE(write(original, "z", 1) == 1);
  check("dup2 clears old event and old watch", quiet(q));
  REQUIRE(write(other, "z", 1) == 1);
  check("reused fd observes new file", take(q, file, NOTE_WRITE, 10, 300));
  REQUIRE(close(file) == 0);
  REQUIRE(write(other, "z", 1) == 1);
  check("close stops watching still-open inode", quiet(q));
  REQUIRE(dup2(original, file) == file);
  watch(q, file, EV_ADD | EV_CLEAR, NOTE_WRITE, 11);
  int alias = dup(q);
  REQUIRE(alias >= 0 && close(q) == 0);
  pid_t child = fork();
  REQUIRE(child >= 0);
  if (!child) _exit(write(original, "z", 1) == 1 ? 0 : 1);
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  check("queue alias and forked writer", take(alias, file, NOTE_WRITE, 11, 300));
  REQUIRE(close(alias) == 0);
  watch(q2, file, EV_ADD | EV_CLEAR, NOTE_WRITE, 12);
  REQUIRE(write(file, "x", 1) == 1);
  check("zero-timeout collection", take(q2, file, NOTE_WRITE, 12, 0));
  watch(q2, file, EV_DELETE, 0, 0);
  REQUIRE(write(file, "x", 1) == 1);
  check("explicit deletion", quiet(q2));
  struct kevent bad, receipt;
  EV_SET(&bad, (uintptr_t)-1, EVFILT_VNODE, EV_ADD | EV_RECEIPT, NOTE_WRITE, 0, NULL);
  check("bad descriptor receipt", kevent(q2, &bad, 1, &receipt, 1, NULL) == 1 &&
        (receipt.flags & EV_ERROR) && receipt.data == EBADF);
  errno = 0;
  bad.flags = EV_ADD;
  check("bad descriptor without receipt", kevent(q2, &bad, 1, NULL, 0, NULL) == -1 && errno == EBADF);

  // An application may use high descriptors. Replacing the private source's
  // number must leave all subscribers alive and the descriptor usable.
  watch(q2, file, EV_ADD | EV_CLEAR, NOTE_WRITE, 13);
  REQUIRE(dup2(other, 1024) == 1024);
  REQUIRE(write(file, "a", 1) == 1);
  check("high descriptor replacement", take(q2, file, NOTE_WRITE, 13, 300));
  REQUIRE(close(1024) == 0);
  enum { Many = 150 };
  int copies[Many];
  for (int i = 0; i < Many; ++i) {
    copies[i] = dup(file);
    REQUIRE(copies[i] >= 0);
    watch(q2, copies[i], EV_ADD | EV_CLEAR, NOTE_WRITE, (uintptr_t)(1000 + i));
  }
  REQUIRE(write(file, "b", 1) == 1);
  struct kevent batch[64];
  struct timespec wait = {0, 300000000};
  int total = 0;
  while (total < Many + 1) {
    int got = kevent(q2, NULL, 0, batch, 64, &wait);
    if (got < 1) break;
    for (int j = 0; j < got; ++j) {
      uintptr_t cookie = (uintptr_t)batch[j].udata;
      REQUIRE(cookie == 13 || (cookie >= 1000 && cookie < 1000 + Many));
      REQUIRE(batch[j].ident == (uintptr_t)(cookie == 13 ? file : copies[cookie - 1000]));
      REQUIRE(batch[j].filter == EVFILT_VNODE && batch[j].fflags == NOTE_WRITE);
    }
    total += got;
  }
  check("shared-inode fanout across short event lists", total == Many + 1 && quiet(q2));
  for (int i = 0; i < Many; ++i) REQUIRE(close(copies[i]) == 0);
  REQUIRE(write(file, "c", 1) == 1);
  check("surviving subscriber", take(q2, file, NOTE_WRITE, 13, 300) && quiet(q2));
  REQUIRE(close(file) == 0 && close(other) == 0 && close(original) == 0);
  REQUIRE(close(dir) == 0 && close(q2) == 0);
  REQUIRE(unlink("second") == 0 && unlink("other") == 0 && chdir("/") == 0 && rmdir(temp) == 0);
  dprintf(2, "vnode failures %d\n", failures);
  return failures != 0;
}
