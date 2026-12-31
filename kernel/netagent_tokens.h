// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Tuxintosh: the tokens of network agents. A provider gives the kernel tokens for its agent
// and asks how many are left. networkserviceproxy fetches TLS session tickets until the
// count passes its low-water mark. An answer that is always 0 makes it connect without end.
//
// Option numbers, lengths and limits from XNU bsd/net/network_agent.{h,c}. NECP clients
// cannot take a token here (NECP_CLIENT_ACTION_ACQUIRE_AGENT_TOKEN), so only the number is
// kept, not the bytes.
//
// The state belongs to the open control socket: networkserviceproxy duplicates it and leaves
// a copy with UserEventAgent while it is not running. SO_COOKIE follows dup, fork and
// SCM_RIGHTS and is not used again, so an entry of a closed socket is only stale. The
// bounded tables drop the entry that was not used for the longest time.
#include <cerrno>
#include <cstdint>
#include <cstring>

#include "shm.h"

namespace idroid::netagent {
constexpr char kControlName[] = "com.apple.net.netagent";
constexpr uint32_t kControlId = 3;
constexpr int kLevel = 2;  // SYSPROTO_CONTROL
constexpr int kUnregister = 2, kAddToken = 21, kFlushTokens = 22, kTokenCount = 23,
              kTokenLowWater = 24, kSessionMode = 28, kUnregisterAll = 29;
constexpr uint32_t kMaxTokens = 256;
constexpr size_t kMaxTokenSize = 4096, kIdSize = 16;
constexpr size_t kMaxAnswer = kIdSize + sizeof(uint32_t);
constexpr int kNotHandled = -1;

struct Session {
  uint64_t socket, used;
  bool multiple;  // several agents on one socket, each named by its UUID
};
struct Agent {
  uint64_t socket, used;
  uint8_t id[kIdSize];
  uint32_t tokens, low_water;
};
struct Table {
  shm::Lock lock;
  uint64_t clock;
  Session sessions[512];
  Agent agents[1024];
};
inline Table* table;
inline void init() { table = shm::make<Table>(); }

template <typename T, size_t N, typename Match>
T* find(T (&entries)[N], Match match) {
  for (auto& e : entries)
    if (e.socket && match(e)) {
      e.used = ++table->clock;
      return &e;
    }
  return nullptr;
}
template <typename T, size_t N>
T& replace_oldest(T (&entries)[N], uint64_t socket) {
  T* oldest = entries;
  for (auto& e : entries)
    if (e.used < oldest->used) oldest = &e;
  *oldest = {};
  oldest->socket = socket;
  oldest->used = ++table->clock;
  return *oldest;
}
inline Session* session(uint64_t socket) {
  return find(table->sessions, [&](const Session& s) { return s.socket == socket; });
}
inline Agent* agent(uint64_t socket, const uint8_t* id) {
  return find(table->agents, [&](const Agent& a) { return a.socket == socket && !memcmp(a.id, id, kIdSize); });
}

// The guest connected this socket to the control.
inline void connected(uint64_t socket) {
  if (!table || !socket) return;
  shm::Hold hold(table->lock);
  if (!session(socket)) replace_oldest(table->sessions, socket);
}

// setsockopt. head holds the first bytes of the value, up to kMaxAnswer. Returns 0, an errno
// value, or kNotHandled for another socket or option.
inline int set(uint64_t socket, int option, const uint8_t* head, size_t size) {
  if (!table || !socket) return kNotHandled;
  shm::Hold hold(table->lock);
  Session* s = session(socket);
  if (!s) return kNotHandled;
  const size_t prefix = s->multiple ? kIdSize : 0;
  uint8_t id[kIdSize]{};
  if (option == kSessionMode) {
    s->multiple = true;
    return 0;
  }
  if (option == kUnregisterAll || (option == kUnregister && !s->multiple)) {
    for (auto& a : table->agents)
      if (a.socket == socket) a = {};
    return 0;
  }
  if (option != kUnregister && option != kAddToken && option != kFlushTokens && option != kTokenLowWater)
    return kNotHandled;
  if (size < prefix) return EINVAL;
  memcpy(id, head, prefix);
  Agent* a = agent(socket, id);
  switch (option) {
    case kUnregister:
      if (a) *a = {};
      return 0;
    case kFlushTokens:
      if (s->multiple && size != kIdSize) return EINVAL;
      if (a) a->tokens = 0;
      return 0;
    case kAddToken:
      if (size > prefix + kMaxTokenSize) return EINVAL;
      if (!a) {
        a = &replace_oldest(table->agents, socket);
        memcpy(a->id, id, kIdSize);
      }
      if (a->tokens >= kMaxTokens) return EINVAL;
      ++a->tokens;
      return 0;
    default:  // kTokenLowWater
      if (size != prefix + sizeof(uint32_t)) return EINVAL;
      if (!a) {
        a = &replace_oldest(table->agents, socket);
        memcpy(a->id, id, kIdSize);
      }
      memcpy(&a->low_water, head + prefix, sizeof a->low_water);
      return 0;
  }
}

// getsockopt. value has size bytes from the guest, up to kMaxAnswer. In session mode they
// start with the agent's UUID, which stays.
inline int get(uint64_t socket, int option, uint8_t* value, size_t size) {
  if (!table || !socket || (option != kTokenCount && option != kTokenLowWater)) return kNotHandled;
  shm::Hold hold(table->lock);
  Session* s = session(socket);
  if (!s) return kNotHandled;
  const size_t prefix = s->multiple ? kIdSize : 0;
  if (size != prefix + sizeof(uint32_t)) return EINVAL;
  uint8_t id[kIdSize]{};
  memcpy(id, value, prefix);
  const Agent* a = agent(socket, id);
  const uint32_t answer = !a ? 0 : option == kTokenCount ? a->tokens : a->low_water;
  memcpy(value + prefix, &answer, sizeof answer);
  return 0;
}
}  // namespace idroid::netagent
