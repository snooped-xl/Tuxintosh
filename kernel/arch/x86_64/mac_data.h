// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Apfelkern: the five complete tree names installed by fwprep/macos.go.
// The user sees one tree. statfs names the backing volume. Based on iDroid
// 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
#include <cstring>
#include <cstdio>
#include <unistd.h>
#include <sys/stat.h>
#include "darwin.h"
#include "path.h"
#include "trap.h"

namespace apfelkern::macdata {
constexpr int32_t kRoot = 0x1000001, kData = 0x1000002;
constexpr char kOn[] = "/System/Volumes/Data";
// Apfelkern: Linux overlay mounts assign their root inode 2 and start
// reusing small directory numbers independently of the host filesystem.
// Retain raw identities on the persistent volume. Put 32-bit directory
// numbers on other devices into disjoint ranges for this mount lifetime.
// Never use these guest numbers for host locking or rename validation.
inline dev_t host_root_device = 0;
inline uint64_t object_id(const struct stat& st) {
  uint64_t id = static_cast<uint64_t>(st.st_ino);
  if (!idroid::darwin::g_macos_ssv || !S_ISDIR(st.st_mode) ||
      (st.st_dev == host_root_device && id > 2)) return id;
  if (id <= 0xffffffffull && static_cast<uint64_t>(st.st_dev) < (1ull << 30))
    return (1ull << 62) | (static_cast<uint64_t>(st.st_dev) << 32) | id;
  return id;
}
inline bool joined(const char* guest) {
  if (!idroid::darwin::g_macos_ssv || !guest || guest[0] != '/') return false;
  constexpr const char* trees[] = {"/Users", "/Applications", "/Library", "/private", "/opt"};
  for (const char* tree : trees) {
    if (guest[1] != tree[1]) continue;
    const size_t len = strlen(tree);
    if (!strncmp(guest, tree, len) && (!guest[len] || guest[len] == '/')) return true;
  }
  return false;
}
inline bool permits_alias(const char* host) {
  if (!idroid::darwin::g_macos_ssv || idroid::path::in_share(host)) return false;
  char guest[idroid::path::kMax];
  return idroid::path::to_guest(host, guest) && joined(guest);
}
inline bool matches(const char* host, int32_t requested) {
  const int32_t actual = idroid::trap::volume_dev(host);
  return requested == actual ||
         (requested == kData && actual == kRoot && permits_alias(host));
}
inline bool matches_fd(int fd, int32_t requested) {
  char link[48], host[idroid::path::kMax];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(link, host, sizeof host);
  if (n <= 0 || n >= static_cast<ssize_t>(sizeof host)) return false;
  host[n] = 0;
  return matches(host, requested);
}
}  // namespace apfelkern::macdata
