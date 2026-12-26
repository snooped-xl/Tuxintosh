// SPDX-License-Identifier: GPL-3.0-or-later
// VM_REGION_TOP_INFO for a large, sparse, private anonymous self mapping.
// No permissions are changed. Never count a prefix as a complete region.
#pragma once
#include "vm.h"

#ifdef __x86_64__
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace idroid::mig::sparse_top {

using Counter = bool (*)(uint64_t, uint64_t, uint32_t&);
#if defined(PAGEMAP_SCAN) && defined(PAGE_IS_PRESENT) && defined(PAGE_IS_SWAPPED)

// Linux UAPI PROCMAP_QUERY. The NDK headers predate this interface.
struct Query {
  uint64_t size, flags, address, start, end, permissions, page_size, offset, inode;
  uint32_t major_number, minor_number, name_size, build_id_size;
  uint64_t name_addr, build_id_addr;
};
static_assert(sizeof(Query) == 104);
constexpr auto kQuery = _IOWR('f', 17, Query);

inline bool exact(int fd, uint64_t lo, uint64_t hi, int prot) {
  Query q{};
  q.size = sizeof(q);
  q.address = lo;
  return ioctl(fd, kQuery, &q) == 0 && q.start == lo && q.end == hi &&
         q.permissions == static_cast<uint64_t>(prot & 7) && q.page_size == vm::kPage &&
         !q.offset && !q.inode && !q.major_number && !q.minor_number;
}

constexpr uint64_t kMaxProbe = 4ull << 30;
constexpr uint64_t kMaxSpan = 256ull << 30;
constexpr uint64_t kMatch = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;

// Only consider populated runs. Count them with the ordinary mincore
// implementation, which also handles read-faulted zero pages and swap cache.
inline bool scan(int fd, uint64_t lo, uint64_t hi, Counter count, uint32_t& result) {
  page_region runs[64];
  uint64_t bytes = 0;
  uint32_t total = 0;
  for (unsigned batch = 0; batch < 64 && lo < hi; ++batch) {
    pm_scan_arg a{};
    a.size = sizeof(a);
    a.start = lo;
    a.end = hi;
    a.vec = reinterpret_cast<uintptr_t>(runs);
    a.vec_len = sizeof(runs) / sizeof(*runs);
    a.max_pages = (kMaxProbe - bytes) / vm::kPage + 1;
    a.category_anyof_mask = a.return_mask = kMatch;
    const int n = ioctl(fd, PAGEMAP_SCAN, &a);
    if (n < 0 || static_cast<uint64_t>(n) > a.vec_len ||
        a.walk_end <= lo || a.walk_end > hi || (a.walk_end % vm::kPage)) return false;
    uint64_t prev = lo;
    for (int i = 0; i < n; ++i) {
      const auto& r = runs[i];
      if (r.start < prev || r.end <= r.start || r.end > a.walk_end ||
          (r.start | r.end) % vm::kPage ||
          (r.categories != PAGE_IS_PRESENT && r.categories != PAGE_IS_SWAPPED)) return false;
      const uint64_t span = r.end - r.start;
      if (span > kMaxProbe - bytes) return false;
      uint32_t pages = 0;
      if (!count(r.start, r.end, pages) || pages > span / vm::kPage) return false;
      // A page present at the scan but absent at the probe changed under
      // the query. Do not turn that disagreement into a partial answer.
      if (r.categories == PAGE_IS_PRESENT && pages != span / vm::kPage) return false;
      total += pages;
      bytes += span;
      prev = r.end;
    }
    lo = a.walk_end;
  }
  if (lo != hi) return false;
  result = total;
  return true;
}

inline bool resident(uint64_t lo, uint64_t hi, int prot, Counter count, uint32_t& result) {
  if (hi <= lo || !vm::in_big(lo, hi - lo) || hi - lo > kMaxSpan ||
      (lo | hi) % vm::kPage || sysconf(_SC_PAGESIZE) != static_cast<long>(vm::kPage)) return false;
  int maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (maps < 0) return false;
  int pages = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  uint32_t total = 0;
  bool ok = pages >= 0 && exact(maps, lo, hi, prot) &&
            scan(pages, lo, hi, count, total) && exact(maps, lo, hi, prot);
  if (pages >= 0) close(pages);
  close(maps);
  if (ok) result = total;
  return ok;
}

#else
inline bool resident(uint64_t, uint64_t, int, Counter, uint32_t&) { return false; }
#endif
}  // namespace idroid::mig::sparse_top
#endif
