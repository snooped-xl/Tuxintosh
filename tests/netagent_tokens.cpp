// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 tests/netagent_tokens.cpp -o build/host/check-netagent-tokens
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sys/socket.h>
#include <unistd.h>

#include "../kernel/netagent_tokens.h"

namespace idroid::shm {
void Lock::lock() { assert(!s_.exchange(1)); }
void Lock::unlock() { s_ = 0; }
void* alloc(size_t size) { return calloc(1, size); }
}  // namespace idroid::shm

namespace n = idroid::netagent;

static uint32_t read(uint64_t s, int option, const uint8_t* id = nullptr) {
  uint8_t value[n::kMaxAnswer];
  memset(value, 0xa5, sizeof value);
  const size_t prefix = id ? n::kIdSize : 0;
  if (id) memcpy(value, id, prefix);
  assert(n::get(s, option, value, prefix + 4) == 0);
  if (id) assert(!memcmp(value, id, prefix));  // the caller's UUID stays
  uint32_t answer;
  memcpy(&answer, value + prefix, 4);
  return answer;
}

static uint64_t cookie(int fd) {
  uint64_t value = 0;
  socklen_t size = sizeof value;
  assert(!getsockopt(fd, SOL_SOCKET, SO_COOKIE, &value, &size));
  return value;
}

int main() {
  uint8_t value[n::kMaxAnswer]{};
  assert(n::get(1, n::kTokenCount, value, 4) == n::kNotHandled);  // before init
  n::init();

  // Other sockets and other options keep their present answers.
  assert(n::set(1, n::kAddToken, value, 8) == n::kNotHandled);
  assert(n::get(1, n::kTokenCount, value, 4) == n::kNotHandled);
  n::connected(1);
  assert(n::set(1, 1, value, 8) == n::kNotHandled && n::set(1, 3, value, 8) == n::kNotHandled);
  assert(n::get(1, 16, value, 4) == n::kNotHandled);

  // The loop of networkserviceproxy: fetch while at most 3 tickets are left.
  int rounds = 0;
  for (; read(1, n::kTokenCount) <= 3; ++rounds) {
    assert(rounds < 10);
    for (int i = 0; i < 3; ++i) assert(!n::set(1, n::kAddToken, value, 20));
  }
  assert(rounds == 2 && read(1, n::kTokenCount) == 6);

  // Lengths and the limit of XNU.
  assert(n::set(1, n::kAddToken, value, n::kMaxTokenSize + 1) == EINVAL);
  assert(n::get(1, n::kTokenCount, value, 8) == EINVAL);
  for (uint32_t i = 6; i < n::kMaxTokens; ++i) assert(!n::set(1, n::kAddToken, value, n::kMaxTokenSize));
  assert(n::set(1, n::kAddToken, value, 1) == EINVAL && read(1, n::kTokenCount) == n::kMaxTokens);
  assert(!n::set(1, n::kFlushTokens, value, 0) && read(1, n::kTokenCount) == 0);
  const uint32_t mark = 7;
  assert(!n::set(1, n::kTokenLowWater, reinterpret_cast<const uint8_t*>(&mark), 4));
  assert(read(1, n::kTokenLowWater) == 7 && read(1, n::kTokenCount) == 0);
  assert(!n::set(1, n::kAddToken, value, 1) && !n::set(1, n::kUnregister, value, 0));
  assert(read(1, n::kTokenCount) == 0 && read(1, n::kTokenLowWater) == 0);

  // Session mode: each agent of the socket has its own count.
  uint8_t a[n::kMaxAnswer]{1}, b[n::kMaxAnswer]{2};
  n::connected(2);
  assert(!n::set(2, n::kSessionMode, value, 0));
  assert(n::set(2, n::kAddToken, a, 15) == EINVAL && n::set(2, n::kFlushTokens, a, 20) == EINVAL);
  assert(n::set(2, n::kAddToken, a, n::kIdSize + n::kMaxTokenSize + 1) == EINVAL);
  assert(!n::set(2, n::kAddToken, a, 40) && !n::set(2, n::kAddToken, a, 40) && !n::set(2, n::kAddToken, b, 40));
  assert(read(2, n::kTokenCount, a) == 2 && read(2, n::kTokenCount, b) == 1 && read(1, n::kTokenCount) == 0);
  assert(!n::set(2, n::kUnregister, a, 16) && read(2, n::kTokenCount, a) == 0 && read(2, n::kTokenCount, b) == 1);
  assert(!n::set(2, n::kUnregisterAll, value, 0) && read(2, n::kTokenCount, b) == 0);

  // A duplicate is the same socket. A new socket never has the state of a closed one.
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
  const uint64_t key = cookie(pair[0]);
  const int copy = dup(pair[0]);
  n::connected(key);
  assert(!n::set(key, n::kAddToken, value, 4));
  close(pair[0]);
  assert(cookie(copy) == key && read(cookie(copy), n::kTokenCount) == 1);
  close(copy);
  close(pair[1]);
  assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) && cookie(pair[0]) != key && cookie(pair[1]) != key);

  // Full tables drop old sockets, not the one in use.
  for (uint64_t s = 1000; s < 4000; ++s) {
    n::connected(s);
    assert(!n::set(s, n::kAddToken, value, 4) && read(key, n::kTokenCount) == 1);
  }
  assert(n::get(1000, n::kTokenCount, value, 4) == n::kNotHandled && read(3999, n::kTokenCount) == 1);
  puts("netagent tokens: ok");
}
