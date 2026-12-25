// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread tests/intel_activation.cpp -o build/host/check-activation
#include "../kernel/intel_activation.h"

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <sys/resource.h>
#include <sys/un.h>
#include <sys/wait.h>

namespace a = apfelkern::activation;

namespace {
uint64_t cookie(int fd) {
  uint64_t result = 0;
  socklen_t size = sizeof result;
  assert(getsockopt(fd, SOL_SOCKET, SO_COOKIE, &result, &size) == 0 && size == sizeof result);
  return result;
}

int listen_unix(const sockaddr_un& address) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(fd >= 0);
  assert(bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0);
  assert(listen(fd, 5) == 0);
  return fd;
}

struct Handoff {
  uint64_t key, cookie;
};

void check_consumer(int pipe) {
  Handoff h{};
  assert(recv(pipe, &h, sizeof h, 0) == sizeof h);
  // This process forked before the listener even existed. The queued right
  // must work without a shared userspace map of the parent's later writes.
  int first = a::copy(h.key);
  int second = a::copy(h.key);
  assert(first >= 0 && second >= 0 && first != second);
  assert(cookie(first) == h.cookie && cookie(second) == h.cookie);
  assert(!a::internal(first) && !a::internal(second));
  assert(a::publish(first) == 0);  // the creator alone may publish
  close(first);
  int peer = accept(second, nullptr, nullptr);
  assert(peer >= 0);
  char input = 0;
  assert(read(peer, &input, 1) == 1 && input == 'Q');
  assert(write(peer, "R", 1) == 1);
  close(peer);
  close(second);
  close(pipe);
  _exit(0);
}
}  // namespace

int main() {
  alarm(10);
  // Match ikernel's own process-local soft limit for its private high FDs.
  rlimit limit{};
  assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
  if (limit.rlim_cur < 1152 + 2 * a::count) {
    limit.rlim_cur = 1152 + 2 * a::count;
    assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
  }
  assert(!a::internal(-1) && !a::internal(0));
  a::init();
  assert(a::used == a::count && a::creator == getpid());
  for (const auto& slot : a::slots) {
    assert(a::internal(slot.in) && a::internal(slot.out));
    assert(fcntl(slot.in, F_GETFD) == FD_CLOEXEC && fcntl(slot.out, F_GETFD) == FD_CLOEXEC);
  }
  for (uint64_t bad : {uint64_t{0}, a::tag - 1, a::tag + a::used, UINT64_MAX}) {
    assert(a::copy(bad) == -1 && errno == EBADF);
  }
  assert(a::copy(a::tag) == -1 && errno == EAGAIN);
  int pipe[2];
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pipe) == 0);
  assert(a::publish(pipe[0]) == 0 && !a::internal(pipe[0]));
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    close(pipe[0]);
    check_consumer(pipe[1]);
  }
  close(pipe[1]);
  // Only test-local Unix endpoints, in a new 0700 directory.
  char temp[] = "/tmp/apfelkern-activation-XXXXXX";
  assert(mkdtemp(temp));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  assert(snprintf(address.sun_path, sizeof address.sun_path, "%s/listener", temp) > 0);
  int listener = listen_unix(address);
  Handoff h{a::publish(listener), cookie(listener)};
  assert(h.key == a::tag && h.cookie);
  int duplicate = dup(listener);
  assert(duplicate >= 0 && a::publish(duplicate) == h.key);
  close(duplicate);
  close(listener);  // only the SCM_RIGHTS queue retains the socket
  int client = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(client >= 0 && connect(client, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
  assert(unlink(address.sun_path) == 0);
  assert(write(client, "Q", 1) == 1);
  assert(send(pipe[0], &h, sizeof h, MSG_NOSIGNAL) == sizeof h);
  close(pipe[0]);
  char reply = 0;
  assert(read(client, &reply, 1) == 1 && reply == 'R');
  close(client);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

  // The child's copies must not consume the right or permit slot reuse.
  for (unsigned i = 1; i <= a::count; ++i) {
    int fd = listen_unix(address);
    assert(unlink(address.sun_path) == 0);
    uint64_t key = a::publish(fd);
    if (i == a::count) {
      assert(!key);
    } else {
      assert(key == a::tag + i);
      int copy = a::copy(key);
      assert(copy >= 0 && cookie(copy) == cookie(fd) && cookie(copy) != h.cookie);
      close(copy);
    }
    close(fd);
  }
  assert(rmdir(temp) == 0);
  int original = a::copy(h.key);
  assert(original >= 0 && cookie(original) == h.cookie && a::publish(original) == h.key);
  close(original);
  for (const auto& slot : a::slots) {
    close(slot.in);
    close(slot.out);
  }
  puts("Activation passed: inherited queues, listener round-trip, repeated copies, invalid rights and capacity");
}
