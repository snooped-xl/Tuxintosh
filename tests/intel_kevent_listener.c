// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone guest regression for an event-driven UNIX listener.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { dprintf(2, "ERROR line %d %s errno %d\n", \
      __LINE__, #e, errno); _exit(2); } } while (0)
static int failures;
static const struct timespec half_second = {0, 500000000};
static const struct timespec brief = {0, 5000000};
static volatile sig_atomic_t caught;
static void handler(int sig) { if (sig == SIGTERM) caught = 1; }

static int client(struct sockaddr_un *addr) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(fd >= 0 && connect(fd, (struct sockaddr *)addr, sizeof(*addr)) == 0);
  return fd;
}

static void run_listener(int edge, int two) {
  struct sockaddr_un addr = {.sun_family=AF_UNIX, .sun_len=sizeof(addr)};
  snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/lab-listener-%d-%d-%d", getpid(), edge, two);
  int server = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(server >= 0);
  CHECK(bind(server, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(server, 8) == 0);
  CHECK(!(fcntl(server, F_GETFL) & O_NONBLOCK));
  int q = kqueue();
  CHECK(q >= 0);
  struct kevent ev, out;
  EV_SET(&ev, server, EVFILT_READ, EV_ADD | (edge ? EV_CLEAR : 0), 0, 0, NULL);
  CHECK(kevent(q, &ev, 1, NULL, 0, NULL) == 0);
  int stale = 0;
  for (int i = 0; i < 10; ++i) {
    int first = client(&addr);
    int second = two ? client(&addr) : -1;
    for (int j = 0; j < 1 + two; ++j) {
      CHECK(kevent(q, NULL, 0, &out, 1, &half_second) == 1);
      CHECK(out.ident == (uintptr_t)server && out.filter == EVFILT_READ && out.data >= 1);
      // Normal work between receiving a batch and handling this listener.
      // This also gives epoll time to notice the still-pending connection.
      usleep(3000);
      int peer = accept(server, NULL, NULL);
      CHECK(peer >= 0 && close(peer) == 0);
    }
    struct pollfd f = {server, POLLIN, 0};
    CHECK(poll(&f, 1, 0) == 0);
    int n = kevent(q, NULL, 0, &out, 1, &brief);
    CHECK(n == 0 || (n == 1 && out.ident == (uintptr_t)server));
    stale += n;
    CHECK(close(first) == 0);
    if (two) CHECK(close(second) == 0);
  }
  CHECK(close(q) == 0 && close(server) == 0 && unlink(addr.sun_path) == 0);
  dprintf(2, "%s %s %d pending, stale listener notifications %d of 10\n", stale ? "FAIL" : "PASS",
          edge ? "EV_CLEAR" : "level", 1 + two, stale);
  failures += !!stale;
}

static void run_signal(void) {
  int q = kqueue();
  CHECK(q >= 0);
  struct sigaction sa = {.sa_handler = handler};
  sigemptyset(&sa.sa_mask);
  CHECK(sigaction(SIGTERM, &sa, NULL) == 0);
  struct kevent out;
  pid_t parent = getpid(), pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    usleep(50000);
    _exit(kill(parent, SIGTERM) == 0 ? 0 : 1);
  }
  uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
  errno = 0;
  int result = kevent(q, NULL, 0, &out, 1, &half_second), err = errno;
  uint64_t ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1000000;
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  CHECK(close(q) == 0);
  int ok = result == -1 && err == EINTR && caught && ms < 450;
  dprintf(2, "%s caught SIGTERM during kevent, result %d errno %d caught %d after %llu ms\n",
          ok ? "PASS" : "FAIL", result, err, (int)caught, (unsigned long long)ms);
  failures += !ok;
}

int main(void) {
  run_listener(0, 0);
  run_listener(0, 1);
  run_listener(1, 0);
  run_signal();
  return failures != 0;
}
