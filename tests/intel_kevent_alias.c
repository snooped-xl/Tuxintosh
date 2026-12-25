// SPDX-License-Identifier: GPL-3.0-or-later
// Intel macOS guest test. Build with the macOS SDK and run under ikernel.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
  int saved = errno; \
  dprintf(2, "FAIL line %d: %s (errno %d)\n", __LINE__, #expr, saved); \
  _exit(1); \
} } while (0)

static const struct timespec immediate = {0, 0};

static void change(int fd, uintptr_t ident, unsigned short flags, unsigned int notes) {
  struct kevent ev;
  EV_SET(&ev, ident, EVFILT_USER, flags, notes, 0, NULL);
  CHECK(kevent(fd, &ev, 1, NULL, 0, NULL) == 0);
}

static void deliver(int from, int to, uintptr_t ident) {
  struct kevent ev;
  change(from, ident, 0, NOTE_TRIGGER);
  CHECK(kevent(to, NULL, 0, &ev, 1, &immediate) == 1);
  CHECK(!(ev.flags & EV_ERROR) && ev.filter == EVFILT_USER && ev.ident == ident);
  // EV_CLEAR consumes this activation across every descriptor for the queue.
  CHECK(kevent(from, NULL, 0, &ev, 1, &immediate) == 0);
}

static void invalid(int fd) {
  struct kevent ev;
  errno = 0;
  CHECK(kevent(fd, NULL, 0, &ev, 1, &immediate) == -1 && errno == EBADF);
}

static int readable(int fd, int timeout_ms) {
  struct pollfd pfd = {.fd = fd, .events = POLLIN};
  int n = poll(&pfd, 1, timeout_ms);
  CHECK(n == 0 || (n == 1 && pfd.revents == POLLIN));
  if (fd < FD_SETSIZE) {
    struct timeval zero = {0, 0};
    fd_set reads;
    FD_ZERO(&reads);
    FD_SET(fd, &reads);
    CHECK(select(fd + 1, &reads, NULL, NULL, &zero) == n);
    CHECK(!!FD_ISSET(fd, &reads) == n);
  }
  return n;
}

static uintptr_t take(int fd, short filter) {
  struct kevent ev;
  CHECK(kevent(fd, NULL, 0, &ev, 1, &immediate) == 1);
  CHECK(!(ev.flags & EV_ERROR) && ev.filter == filter);
  return ev.ident;
}

// An external loop can poll one descriptor and drain events through another.
static void readiness(void) {
  int q = kqueue();
  CHECK(q >= 0);
  int copy = fcntl(q, F_DUPFD_CLOEXEC, 0);
  CHECK(copy >= 0);
  change(q, 31, EV_ADD | EV_CLEAR, 0);
  CHECK(!readable(copy, 0));
  change(copy, 31, 0, NOTE_TRIGGER);
  change(q, 31, 0, NOTE_TRIGGER);
  CHECK(readable(q, 0) && readable(copy, 0));
  CHECK(take(copy, EVFILT_USER) == 31);
  CHECK(!readable(q, 0) && !readable(copy, 10));

  // A short event list leaves the rest of the queue readable.
  change(copy, 32, EV_ADD | EV_CLEAR, NOTE_TRIGGER);
  change(q, 31, 0, NOTE_TRIGGER);
  CHECK(readable(copy, 0));
  uintptr_t first = take(q, EVFILT_USER);
  CHECK(first == 31 || first == 32);
  CHECK(readable(copy, 0));
  CHECK(close(q) == 0);
  CHECK(take(copy, EVFILT_USER) == (first == 31 ? 32 : 31));
  CHECK(!readable(copy, 0));

  // A level event persists until it is disabled or removed.
  change(copy, 33, EV_ADD, NOTE_TRIGGER);
  CHECK(take(copy, EVFILT_USER) == 33 && readable(copy, 0));
  change(copy, 33, EV_DISABLE, 0);
  CHECK(!readable(copy, 0));
  change(copy, 33, EV_ENABLE, 0);
  CHECK(readable(copy, 0));
  change(copy, 33, EV_DELETE, 0);
  CHECK(!readable(copy, 0));

  // A disabled watch must not wake poll. Re-enabling it surfaces the
  // pending event. After delivery, EV_DISPATCH disables the watch again.
  change(copy, 34, EV_ADD | EV_CLEAR | EV_DISPATCH | EV_DISABLE, NOTE_TRIGGER);
  CHECK(!readable(copy, 0));
  change(copy, 34, EV_ENABLE, 0);
  CHECK(readable(copy, 0) && take(copy, EVFILT_USER) == 34);
  change(copy, 34, 0, NOTE_TRIGGER);
  CHECK(!readable(copy, 0));
  change(copy, 34, EV_ENABLE, 0);
  CHECK(readable(copy, 0) && take(copy, EVFILT_USER) == 34);
  CHECK(!readable(copy, 0));

  struct kevent ev;
  EV_SET(&ev, 35, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 10, NULL);
  CHECK(kevent(copy, &ev, 1, NULL, 0, NULL) == 0);
  CHECK(readable(copy, 1000) && take(copy, EVFILT_TIMER) == 35);
  CHECK(!readable(copy, 0));

  // The epoll helper activates the watch asynchronously. Closing the watched
  // descriptor must also clear readability when an event is still queued.
  int pipefd[2];
  CHECK(pipe(pipefd) == 0);
  EV_SET(&ev, pipefd[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
  CHECK(kevent(copy, &ev, 1, NULL, 0, NULL) == 0);
  CHECK(write(pipefd[1], "x", 1) == 1 && readable(copy, 1000));
  CHECK(take(copy, EVFILT_READ) == (uintptr_t)pipefd[0]);
  char byte;
  CHECK(read(pipefd[0], &byte, 1) == 1 && byte == 'x');
  CHECK(!readable(copy, 0));
  CHECK(write(pipefd[1], "y", 1) == 1 && readable(copy, 1000));
  CHECK(close(pipefd[0]) == 0 && !readable(copy, 0));
  CHECK(close(pipefd[1]) == 0 && close(copy) == 0);
}

int main(void) {
  int original = kqueue();
  CHECK(original >= 0);
  change(original, 11, EV_ADD | EV_CLEAR, 0);
  int first = fcntl(original, F_DUPFD_CLOEXEC, 0);
  CHECK(first >= 0 && fcntl(first, F_GETFD) == FD_CLOEXEC);
  int second = fcntl(first, F_DUPFD_CLOEXEC, 0);
  CHECK(second >= 0 && fcntl(second, F_GETFD) == FD_CLOEXEC);
  deliver(second, original, 11);
  CHECK(close(original) == 0);
  invalid(original);
  deliver(first, second, 11);
  CHECK(close(first) == 0);
  invalid(first);
  deliver(second, second, 11);

  // Cross the low-fd tracking bitmap in both directions.
  int high = fcntl(second, F_DUPFD_CLOEXEC, 1100);
  CHECK(high >= 1100 && fcntl(high, F_GETFD) == FD_CLOEXEC);
  int higher = fcntl(high, F_DUPFD, high + 1);
  CHECK(higher > high && fcntl(higher, F_GETFD) == 0);
  CHECK(close(second) == 0);
  int low = dup(higher);
  CHECK(low >= 0 && low < 1024);
  deliver(low, high, 11);
  deliver(high, higher, 11);

  // A guest fork starts without the parent's kqueues, including aliases.
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    _exit(fcntl(high, F_GETFD) == -1 && errno == EBADF &&
          fcntl(higher, F_GETFD) == -1 && errno == EBADF &&
          fcntl(low, F_GETFD) == -1 && errno == EBADF ? 0 : 2);
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  deliver(higher, low, 11);

  // Replace the primary with another queue, then reuse its number for a file.
  int other = kqueue();
  CHECK(other >= 0);
  change(other, 22, EV_ADD | EV_CLEAR, 0);
  CHECK(dup2(other, high) == high);
  deliver(high, other, 22);
  deliver(low, higher, 11);
  CHECK(dup2(high, high) == high);
  CHECK(close(other) == 0);
  deliver(high, high, 22);
  CHECK(dup2(STDERR_FILENO, high) == high);
  invalid(high);
  CHECK(dup2(low, high) == high);
  deliver(higher, high, 11);
  CHECK(close(low) == 0 && close(higher) == 0);
  deliver(high, high, 11);
  CHECK(close(high) == 0);
  invalid(high);
  invalid(-1);
  readiness();
  puts("PASS kqueue poll/select readiness, partial drains, disable, delete and watched close");
  puts("PASS kqueue aliases, shared events, close, high fds, fork, dup2, reuse and EBADF");
  return 0;
}
