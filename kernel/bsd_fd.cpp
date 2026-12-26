// SPDX-License-Identifier: GPL-3.0-or-later

// getdirentries64: Linux getdents64 entries repacked as Darwin's struct dirent (8-byte
// records, 64-bit inode), and the directory offset bookkeeping of XNU's
// getdirentries_common.
#include "bsd_fd.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "darwin.h"

namespace idroid::bsd_fd {
namespace d = idroid::darwin;

bool listed_at(const uint8_t* block, size_t used, size_t* at, Listed* out) {
  // Darwin's record: d_ino, d_seekoff, d_reclen, d_namlen, d_type, d_name, 8-aligned.
  if (*at + 21 > used) return false;
  uint16_t reclen, namlen;
  memcpy(&reclen, block + *at + 16, 2);
  memcpy(&namlen, block + *at + 18, 2);
  // The name is terminated inside the record: 21 bytes of header, then the name and its NUL,
  // rounded up to eight. A record shorter than that is not one this module wrote.
  if (reclen < 22 || *at + reclen > used || reclen < 22 + namlen) return false;
  memcpy(&out->ino, block + *at, 8);
  out->namlen = namlen;
  out->name = reinterpret_cast<const char*>(block + *at + 21);
  *at += reclen;
  return true;
}

bool listed_is_dot(const Listed& e) {
  return (e.namlen == 1 && e.name[0] == '.') || (e.namlen == 2 && e.name[0] == '.' && e.name[1] == '.');
}

// Apfelkern: Darwin callers (including CGL) can skip the first two records
// as "." and "..". Hashed Linux directories may put them anywhere. Exchange
// names with the first two slots, leaving every native resume cookie in its
// original position. No descriptor table or synthetic seek offsets are needed.
namespace {
struct Prefix {
  const dirent64* first[2]{};
  const dirent64* moved[2]{};
  bool active = false;

  static int dot(const char* name) {
    if (name[0] == '.') {
      if (name[1] == 0) return 0;
      if (name[1] == '.' && name[2] == 0) return 1;
    }
    return -1;
  }

  void init(const char* raw, long n) {
    if (n <= 0) return;
    first[0] = reinterpret_cast<const dirent64*>(raw);
    if (first[0]->d_reclen >= n) return;
    first[1] = reinterpret_cast<const dirent64*>(raw + first[0]->d_reclen);
    int a = dot(first[0]->d_name), b = dot(first[1]->d_name);
    if (a == 0 && b == 1) return;
    // Only ordinary entries can be displaced. Each is returned in a slot
    // whose original dot was not already present in the first pair.
    if (a < 0) moved[b == 0 ? 1 : 0] = first[0];
    if (b < 0) moved[a == 1 ? 0 : 1] = first[1];
    active = true;
  }
};
}  // namespace

int64_t getdirentries64(int fd, uint8_t* out, size_t cap, int64_t* base, int* err) {
  // Where the block starts: XNU's getdirentries_common returns loff, the offset before
  // the read, in basep (getdirentries(2): "the position of the block read").
  off_t start = lseek(fd, 0, SEEK_CUR);
  if (start < 0) {
    *err = d::err(errno);
    return -1;
  }
  alignas(dirent64) char buf[8192];
  // Even a 24-byte guest read can require the two longest Linux names.
  // Look ahead on a separate open file description when resuming a block.
  alignas(dirent64) char head[2 * sizeof(dirent64)];
  long n = syscall(SYS_getdents64, fd, buf, sizeof buf);
  if (n < 0) {
    *err = d::err(errno);
    return -1;
  }
  Prefix order;
  if (n && !start) {
    order.init(buf, n);
    if (!order.first[1]) {
      *err = d::err(EIO);
      lseek(fd, start, SEEK_SET);
      return -1;
    }
  }
  if (n && start) {
    // Apfelkern: never mix a reordered prefix with raw continuation records.
    // Use an independent cursor first. Under descriptor pressure the original
    // descriptor still works, so peek there and restore its chunk end.
    int copy = openat(fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    long got = -1;
    if (copy >= 0) {
      got = syscall(SYS_getdents64, copy, head, sizeof head);
      close(copy);
    }
    if (got < 0) {
      off_t end = lseek(fd, 0, SEEK_CUR);
      if (end >= 0 && lseek(fd, 0, SEEK_SET) >= 0) {
        got = syscall(SYS_getdents64, fd, head, sizeof head);
        if (got >= 0 && lseek(fd, end, SEEK_SET) < 0) got = -1;
      }
    }
    if (got > 0) order.init(head, got);
    if (!order.first[1]) {
      *err = d::err(got < 0 ? errno : EIO);
      lseek(fd, start, SEEK_SET);
      return -1;
    }
  }
  size_t used = 0;
  off_t pos = start;
  for (long i = 0; i < n;) {
    auto* slot = reinterpret_cast<const dirent64*>(buf + i);
    const dirent64* e = slot;
    const char* name = slot->d_name;
    uint64_t ino = slot->d_ino;
    unsigned char type = slot->d_type;
    if (order.active) {
      int index = !pos ? 0 : pos == order.first[0]->d_off ? 1 : -1;
      if (index >= 0) {
        name = index ? ".." : ".";
        struct stat st{};
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
          *err = d::err(errno);
          lseek(fd, start, SEEK_SET);
          return -1;
        }
        ino = st.st_ino;
        type = DT_DIR;
      } else if (int doti = Prefix::dot(name); doti >= 0 && order.moved[doti]) {
        e = order.moved[doti];
        name = e->d_name;
        ino = e->d_ino;
        type = e->d_type;
      }
    }
    size_t namlen = strlen(name);
    size_t rec = (22 + namlen + 7) & ~size_t{7};
    if (rec > cap - used) {
      if (lseek(fd, pos, SEEK_SET) < 0) {
        *err = d::err(errno);
        return -1;
      }
      if (!used) {
        *err = d::err(EINVAL);
        return -1;
      }
      break;
    }
    uint8_t* r = out + used;
    uint64_t seek = static_cast<uint64_t>(slot->d_off);
    uint16_t reclen = static_cast<uint16_t>(rec), nl = static_cast<uint16_t>(namlen);
    memcpy(r, &ino, 8);
    memcpy(r + 8, &seek, 8);
    memcpy(r + 16, &reclen, 2);
    memcpy(r + 18, &nl, 2);
    memset(r + 21 + namlen, 0, rec - 21 - namlen);
    r[20] = type;
    memcpy(r + 21, name, namlen);
    used += rec;
    pos = slot->d_off;
    i += slot->d_reclen;
  }
  if (base) *base = start;
  return static_cast<int64_t>(used);
}

}  // namespace idroid::bsd_fd
