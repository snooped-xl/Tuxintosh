// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread tests/intel_channels.cpp -o build/host/intel-channels
// Host-only regression for fileports carrying connected sockets and pipe ends.
#include "../kernel/intel_channels.h"

#include <barrier>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace ch = apfelkern::channels;

namespace {

unsigned open_fds(unsigned* internal = nullptr) {
  DIR* d = opendir("/proc/self/fd");
  assert(d);
  unsigned count = 0;
  while (auto* entry = readdir(d)) {
    if (entry->d_name[0] == '.') continue;
    int fd = atoi(entry->d_name);
    if (fd == dirfd(d)) continue;
    ++count;
    if (internal && ch::internal(fd)) {
      assert(fd >= 1024 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
      ++*internal;
    }
  }
  closedir(d);
  return count;
}

uint64_t cookie(int fd) {
  uint64_t value = 0;
  socklen_t length = sizeof value;
  assert(!getsockopt(fd, SOL_SOCKET, SO_COOKIE, &value, &length));
  assert(length == sizeof value && value);
  return value;
}

void finished(pid_t pid) {
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

struct Right {
  uint64_t key, cookie;
};

void siblings(int type) {
  // Only numeric fileport keys and expected identities go down these pipes.
  // Neither receiver inherits the stream, which the sender creates later.
  int to_child[2], to_parent[2];
  assert(!pipe(to_child) && !pipe(to_parent));
  pid_t receiver = fork();
  assert(receiver >= 0);
  if (!receiver) {
    alarm(10);
    close(to_child[1]);
    close(to_parent[0]);
    close(to_parent[1]);
    Right right{};
    assert(read(to_child[0], &right, sizeof right) == sizeof right);
    close(to_child[0]);
    const auto baseline = open_fds();
    int a = ch::copy(right.key), b = ch::copy(right.key);
    assert(a >= 0 && b >= 0 && a != b);
    assert(!ch::internal(a) && !ch::internal(b));
    assert(cookie(a) == right.cookie && cookie(b) == right.cookie);
    ch::drop(right.key);
    assert(ch::copy(right.key) == -1);
    char byte;
    assert(read(a, &byte, 1) == 1 && byte == 'Q');
    close(a);
    assert(write(b, "R", 1) == 1);
    close(b);
    assert(open_fds() == baseline);
    _exit(0);
  }
  pid_t sender = fork();
  assert(sender >= 0);
  if (!sender) {
    alarm(10);
    close(to_child[0]);
    close(to_child[1]);
    close(to_parent[0]);
    const auto baseline = open_fds();
    int pair[2];
    assert(!socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair));
    Right rights[2]{};
    for (unsigned i = 0; i < 2; ++i) {
      rights[i] = {ch::publish(pair[i]), cookie(pair[i])};
      assert(rights[i].key);
      close(pair[i]);
    }
    assert(open_fds() == baseline);
    assert(write(to_parent[1], rights, sizeof rights) == sizeof rights);
    close(to_parent[1]);
    _exit(0);
  }
  close(to_parent[1]);
  close(to_child[0]);
  Right rights[2]{};
  assert(read(to_parent[0], rights, sizeof rights) == sizeof rights);
  close(to_parent[0]);
  finished(sender);
  assert(write(to_child[1], rights, sizeof rights[0]) == sizeof rights[0]);
  close(to_child[1]);
  int peer = ch::copy(rights[1].key);
  assert(peer >= 0 && cookie(peer) == rights[1].cookie);
  ch::drop(rights[1].key);
  assert(write(peer, "Q", 1) == 1);
  char byte;
  assert(read(peer, &byte, 1) == 1 && byte == 'R');
  finished(receiver);
  assert(!read(peer, &byte, 1));
  close(peer);
  for (auto r : rights) assert(ch::copy(r.key) == -1);
}

void pipe_ends() {
  int p[2];
  assert(!pipe2(p, O_NONBLOCK | O_CLOEXEC));
  uint64_t reader = ch::publish(p[0]), writer = ch::publish(p[1]);
  assert(reader && writer && reader != writer);
  close(p[0]);
  close(p[1]);
  int r = ch::copy(reader), w = ch::copy(writer);
  assert(r >= 0 && w >= 0 && !ch::internal(r) && !ch::internal(w));
  assert((fcntl(r, F_GETFL) & (O_NONBLOCK | O_ACCMODE)) == (O_NONBLOCK | O_RDONLY));
  assert((fcntl(w, F_GETFL) & (O_NONBLOCK | O_ACCMODE)) == (O_NONBLOCK | O_WRONLY));
  ch::drop(reader);
  char byte;
  assert(write(w, "P", 1) == 1 && read(r, &byte, 1) == 1 && byte == 'P');
  close(w);
  assert(read(r, &byte, 1) == -1 && errno == EAGAIN);  // Queue still holds a writer.
  ch::drop(writer);
  assert(!read(r, &byte, 1));  // The last queued writer went away, too.
  close(r);
  assert(!ch::publish(r));
  assert(ch::copy(reader) == -1 && ch::copy(writer) == -1);
}

void capacity() {
  // Keep all keys live. Reusing a sender's descriptor number must not change
  // any previously published file description.
  Right rights[ch::count]{};
  int peers[ch::count];
  for (unsigned i = 0; i < ch::count; ++i) {
    int p[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, p));
    rights[i] = {ch::publish(p[0]), cookie(p[0])};
    assert(rights[i].key);
    peers[i] = p[1];
    close(p[0]);
  }
  int extra[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, extra));
  errno = 0;
  assert(!ch::publish(extra[0]) && errno == ENFILE);
  constexpr unsigned middle = ch::count / 2;
  uint64_t stale = rights[middle].key;
  int first = ch::copy(stale);
  assert(first >= 0 && cookie(first) == rights[middle].cookie);
  ch::drop(stale);
  uint64_t next = ch::publish(extra[0]);
  assert(next && next != stale);
  rights[middle] = {next, cookie(extra[0])};
  close(extra[0]);
  ch::drop(stale);  // Delayed and repeated cleanup must not touch the new slot.
  assert(ch::copy(stale) == -1);
  assert(cookie(first) != rights[middle].cookie);
  close(first);
  char byte;
  assert(!read(peers[middle], &byte, 1));
  close(peers[middle]);
  peers[middle] = extra[1];
  for (unsigned i = 0; i < ch::count; ++i) {
    int copy = ch::copy(rights[i].key);
    assert(copy >= 0 && cookie(copy) == rights[i].cookie);
    close(copy);
    ch::drop(rights[i].key);
    assert(!read(peers[i], &byte, 1));
    close(peers[i]);
  }
}

void racing_reuse() {
  // A makefd racing a final release may fail or return the old description.
  // The next generation's socket must never be returned to the old caller.
  int p[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, p));
  const uint64_t old_cookie = cookie(p[0]), next_cookie = cookie(p[1]);
  assert(old_cookie != next_cookie);
  constexpr int rounds = 256;
  uint64_t old = 0;
  std::barrier step(2);
  std::thread consumer([&] {
    for (int round = 0; round < rounds; ++round) {
      step.arrive_and_wait();
      for (int repeat = 0; repeat < 8; ++repeat) {
        int fd = ch::copy(old);
        if (fd < 0) continue;
        assert(cookie(fd) == old_cookie);
        close(fd);
      }
      step.arrive_and_wait();
    }
  });
  for (int round = 0; round < rounds; ++round) {
    old = ch::publish(p[0]);
    assert(old);
    step.arrive_and_wait();
    ch::drop(old);
    uint64_t next = ch::publish(p[1]);
    assert(next && next != old);
    step.arrive_and_wait();
    assert(ch::copy(old) == -1);
    int fd = ch::copy(next);
    assert(fd >= 0 && cookie(fd) == next_cookie);
    close(fd);
    ch::drop(next);
  }
  consumer.join();
  close(p[0]);
  close(p[1]);
}

}  // namespace

int main() {
  alarm(20);
  rlimit limit{};
  assert(!getrlimit(RLIMIT_NOFILE, &limit));
  if (limit.rlim_cur < 4096) {
    limit.rlim_cur = limit.rlim_max < 4096 ? limit.rlim_max : 4096;
    assert(!setrlimit(RLIMIT_NOFILE, &limit));
  }
  const auto original = open_fds();
  ch::init();
  unsigned internal = 0;
  const auto baseline = open_fds(&internal);
  assert(internal == 2 * ch::count && baseline == original + internal);
  assert(!ch::internal(-1) && !ch::internal(0));
  assert(ch::copy(0) == -1 && ch::copy(UINT64_MAX) == -1);
  ch::drop(0);
  ch::drop(UINT64_MAX);
  int regular = memfd_create("channel-regular", MFD_CLOEXEC);
  assert(regular >= 0 && !ch::publish(regular));
  close(regular);
  siblings(SOCK_STREAM);
  siblings(SOCK_SEQPACKET);
  assert(open_fds() == baseline);
  for (unsigned i = 0; i < 4 * ch::count; ++i) pipe_ends();
  assert(open_fds() == baseline);
  capacity();
  assert(open_fds() == baseline);
  racing_reuse();
  assert(open_fds() == baseline);
  puts("Channels passed for sibling transfers, pipe EOF, concurrent reuse, capacity and fd counts");
}
