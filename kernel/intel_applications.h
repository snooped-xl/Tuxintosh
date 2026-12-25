// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: only the prepared Mac's /Applications needs a supplementary
// group check. The local directory record is authoritative, not /etc/group.
// Read just the four string arrays in the binary plist written by fwprep.
// Unknown layouts, missing records and malformed references fail closed.
#include <cstdint>
#include <memory>
#include <new>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin.h"
#include "path.h"

namespace apfelkern::applications {

class AdminRecord {
  const uint8_t* data;
  size_t table = 0, count = 0, offsets = 0, refs = 0;

  static uint64_t number(const uint8_t* p, size_t n) {
    uint64_t value = 0;
    while (n--) value = (value << 8) | *p++;
    return value;
  }

  // Objects here are ASCII strings, arrays of references, or the root
  // dictionary (one array of keys, then the same number of values).
  const uint8_t* object(uint64_t i, uint8_t kind, size_t width, size_t& n) const {
    if (i >= count) return nullptr;
    size_t at = number(data + table + i * offsets, offsets);
    if (at < 8 || at >= table || data[at] >> 4 != kind) return nullptr;
    n = data[at++] & 15;
    if (n == 15) {
      if (at >= table || data[at] < 0x10 || data[at] > 0x13) return nullptr;
      size_t bytes = size_t{1} << (data[at++] & 15);
      if (bytes > table - at) return nullptr;
      n = number(data + at, bytes);
      at += bytes;
    }
    return n <= (table - at) / width ? data + at : nullptr;
  }

  bool equals(const uint8_t* ref, const char* value) const {
    size_t n;
    const auto* str = object(number(ref, refs), 5, 1, n);
    return str && n == strlen(value) && !memcmp(str, value, n);
  }

 public:
  explicit AdminRecord(const uint8_t* bytes) : data(bytes) {}

  bool contains_session_user(size_t size) {
    if (size < 40 || memcmp(data, "bplist00", 8)) return false;
    const uint8_t* trailer = data + size - 32;
    offsets = trailer[6];
    refs = trailer[7];
    count = number(trailer + 8, 8);
    table = number(trailer + 24, 8);
    if (!offsets || offsets > 8 || !refs || refs > 8 || table < 8 || table > size - 32 ||
        count > (size - 32 - table) / offsets) return false;
    size_t pairs;
    const auto* dict = object(number(trailer + 16, 8), 13, refs * 2, pairs);
    if (!dict) return false;
    auto contains = [&](const char* key, const char* value) {
      for (size_t i = 0; i < pairs; ++i) {
        if (!equals(dict + i * refs, key)) continue;
        size_t n;
        const auto* items = object(number(dict + (pairs + i) * refs, refs), 10, refs, n);
        if (!items) return false;
        for (size_t j = 0; j < n; ++j)
          if (equals(items + j * refs, value)) return true;
        return false;
      }
      return false;
    };
    // prepareMacOSData provisions UID 501 with this name and generated ID.
    // makeSessionUserAdmin records both. Never infer membership from UID alone.
    return contains("name", "admin") && contains("gid", "80") && contains("users", "darwin") &&
           contains("groupmembers", "DAC00501-0000-4000-8000-000000000501");
  }
};

inline bool session_member() {
  // Avoid growing the guest trap stack by two pages on a nested access check.
  struct Scratch { char name[idroid::path::kMax]; uint8_t bytes[4096]; };
  std::unique_ptr<Scratch> tmp(new (std::nothrow) Scratch);
  if (!tmp) return false;
  auto& path = tmp->name;
  if (idroid::path::resolve("/private/var/db/dslocal/nodes/Default/groups/admin.plist",
                            false, path, nullptr, nullptr, true)) return false;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return false;
  struct stat st{};
  auto& data = tmp->bytes;
  // A freshly prepared record is a few hundred bytes. Avoid parsing arbitrary
  // files, or accepting a replacement writable by other guest users.
  const bool regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
  if (regular) idroid::darwin::apply_guest_mode(st, path, fd);
  const bool valid = regular && st.st_uid == 0 && !(st.st_mode & 0022) &&
                     st.st_size >= 40 && static_cast<uint64_t>(st.st_size) <= sizeof data &&
                     read(fd, data, st.st_size) == st.st_size;
  close(fd);
  return valid && AdminRecord(data).contains_session_user(st.st_size);
}

}  // namespace apfelkern::applications
