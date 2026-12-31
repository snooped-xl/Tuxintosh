// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"
#if defined(__x86_64__) && defined(__linux__)
#include "arch/x86_64/nano_hint.h"  // Tuxintosh: sparse nano allocations
#endif

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>

#include "log.h"
#include "memobj.h"
#include "shm.h"

namespace idroid::vm {
namespace {

constexpr uint64_t kPages = (kGuestHi - kGuestLo) / kPage;
alignas(4096) uint64_t g_bits[kPages / 64];  // 1 = used
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
uint64_t g_alloc_cur = 0;  // next-fit page cursor for kAllocHint
uint64_t g_heap_cur = 0;   // next-fit page cursor for kHeapRangeLo
std::atomic<uint64_t> g_used_pages{0};  // total 1-bits in g_bits (includes nesting range)

// Tuxintosh: the low page bitmap omits the host-tracked sparse arenas.
// Count mapped bytes, including no-access reservations but excluding holes.
// The map is authoritative after a partial unmap, a fixed replacement or
// an inherited mapping. Never charge these bytes to physical footprint.
#ifdef __x86_64__
std::atomic<uint64_t> g_sparse_generation{0};
void sparse_changed() { g_sparse_generation.fetch_add(1, std::memory_order_release); }

uint64_t sparse_bytes() {
  static thread_local uint64_t generation = 0, cached = 0;
  const uint64_t current = g_sparse_generation.load(std::memory_order_acquire);
  if (generation == current) return cached;
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return cached;  // leave the cache dirty for the next query
  uint64_t total = 0, from = 0, to = 0;
  // Consume only the hexadecimal interval prefix, even across read boundaries.
  enum { Start, End, Rest } state = Start;
  char buf[8192];
  bool valid = true;
  for (;;) {
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { valid = n == 0 && state == Start; break; }
    const char* p = buf;
    const char* end = buf + n;
    while (p < end) {
      if (state == Rest) {
        const auto* next = static_cast<const char*>(memchr(p, '\n', static_cast<size_t>(end-p)));
        if (!next) break;
        p = next + 1;
        state = Start;
        from = to = 0;
        continue;
      }
      const char c = *p++;
      if (state == Start && c == '-') { state = End; continue; }
      if (state == End && c == ' ') {
        if (to > from && in_host_tracked(from, to-from)) total += to-from;
        state = Rest;
        continue;
      }
      uint64_t& v = state == Start ? from : to;
      if (c >= '0' && c <= '9') v = (v << 4) | static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') v = (v << 4) | static_cast<unsigned>(c - 'a' + 10);
      else { close(fd); return cached; }
    }
  }
  close(fd);
  if (valid && current == g_sparse_generation.load(std::memory_order_acquire)) {
    cached = total;
    generation = current;
  }
  return valid ? total : cached;
}
#else
void sparse_changed() {}
uint64_t sparse_bytes() { return 0; }
#endif

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = (lo_addr - kGuestLo) / kPage;
  uint64_t end = (hi_addr - kGuestLo) / kPage;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    return (g_bits[w] & mask) != 0;
  }
  if (p & 63) {
    if (g_bits[w] & (~0ull << (p & 63))) return true;
    ++w;
  }
  for (; w < w_end; ++w)
    if (g_bits[w]) return true;
  if (end & 63) {
    if (g_bits[w_end] & ((1ull << (end & 63)) - 1)) return true;
  }
  return false;
}

struct Guard {
  Guard() {
    while (g_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__aarch64__)
      asm volatile("yield" ::: "memory");
#endif
    }
  }
  ~Guard() { g_lock.clear(std::memory_order_release); }
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << n) - 1) << (p & 63);
    uint64_t v = g_bits[w] & mask;
    return v ? (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v)) : UINT64_MAX;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    uint64_t v = g_bits[w] & mask;
    if (v) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
    ++w;
  }
  for (; w < w_end; ++w) {
    if (g_bits[w]) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(g_bits[w]));
  }
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    uint64_t v = g_bits[w_end] & mask;
    if (v) return (w_end << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return UINT64_MAX;
}

void set_range_bits(uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  uint64_t delta = 0;
  auto apply = [&](uint64_t idx, uint64_t mask) {
    uint64_t old = g_bits[idx];
    if (v) {
      uint64_t added = mask & ~old;
      if (added) {
        g_bits[idx] = old | mask;
        delta += static_cast<uint64_t>(__builtin_popcountll(added));
      }
    } else {
      uint64_t removed = mask & old;
      if (removed) {
        g_bits[idx] = old & ~mask;
        delta += static_cast<uint64_t>(__builtin_popcountll(removed));
      }
    }
  };
  if (w == w_end) {
    apply(w, ((1ull << (end - p)) - 1) << (p & 63));
  } else {
    if (p & 63) {
      apply(w, ~0ull << (p & 63));
      ++w;
    }
    const uint64_t fill = v ? ~0ull : 0ull;
    for (; w < w_end; ++w) {
      uint64_t old = g_bits[w];
      if (old != fill) {
        g_bits[w] = fill;
        delta += static_cast<uint64_t>(__builtin_popcountll(v ? ~old : old));
      }
    }
    if (end & 63) apply(w_end, (1ull << (end & 63)) - 1);
  }
  if (delta) {
    if (v) g_used_pages.fetch_add(delta, std::memory_order_relaxed);
    else g_used_pages.fetch_sub(delta, std::memory_order_relaxed);
  }
}

void set_range(uint64_t p, uint64_t n, bool v) { set_range_bits(p, n, v); }

// Clears allocator bits in [lo, hi) while leaving [kNestingStart, kNestingEnd) marked used,
// keeping the nesting range's bitmap pages untouched and shared across forks.
void clear_outside_nesting(uint64_t lo, uint64_t hi) {
#if defined(__x86_64__) && defined(__linux__) && defined(MADV_DONTNEED)
  // A complete x86 exec starts with an empty low map. Only this private
  // zero-initialized bitmap occupies these pages. Avoid copying the parent's
  // bits just to clear them, and never discard a partial map or kept range.
  static_assert(sizeof(g_bits) % 4096 == 0);
  if (lo == kGuestLo && hi == kGuestHi && kNestingStart == kNestingEnd &&
      sysconf(_SC_PAGESIZE) == 4096) {
    const int saved = errno;
    if (madvise(g_bits, sizeof(g_bits), MADV_DONTNEED) != 0) {
      // Advice can fail after partial progress. Clear remaining set words
      // without faulting the entire bitmap in as private dirty memory.
      for (auto& word : g_bits)
        if (word) word = 0;
    }
    g_used_pages.store(0, std::memory_order_relaxed);
    errno = saved;
    return;
  }
#endif
  if (lo < kNestingStart) {
    uint64_t end = hi < kNestingStart ? hi : kNestingStart;
    set_range((lo - kGuestLo) / kPage, (end - lo) / kPage, false);
  }
  if (hi > kNestingEnd) {
    uint64_t start = lo > kNestingEnd ? lo : kNestingEnd;
    set_range((start - kGuestLo) / kPage, (hi - start) / kPage, false);
  }
}

}  // namespace

// Tuxintosh: a child may release its inherited GPU window before exec resets
// the VM. Take the page map between updates. Both copies of the private guard
// release their own flag, including on a failed fork in the parent.
pid_t fork_with_map_lock() {
  Guard guard;
  return ::fork();
}

void reserve_all() {
  void* r = mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r != reinterpret_cast<void*>(kGuestLo))
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)kGuestHi, strerror(errno));
  // Keep the commpage nesting area out of the allocator.
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
}

void reset() {
  memobj::reset_local();
  sparse_changed();  // Tuxintosh: exec removes host-tracked mappings.
#ifdef __x86_64__
  munmap(reinterpret_cast<void*>(kNanoLo), kNanoHi - kNanoLo);  // Tuxintosh
  munmap(reinterpret_cast<void*>(kBigLo), kBigHi - kBigLo);     // Tuxintosh: the large reservations
#endif
  mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  // (Not memset: untouched pages of the map stay shared with the parent.)
  clear_outside_nesting(kGuestLo, kGuestHi);
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
}

void reset_keeping(const Range* kept, int nkept) {
  memobj::reset_local();
  sparse_changed();  // Tuxintosh
#ifdef __x86_64__
  munmap(reinterpret_cast<void*>(kNanoLo), kNanoHi - kNanoLo);  // Tuxintosh: the nano allocator's regions
  munmap(reinterpret_cast<void*>(kBigLo), kBigHi - kBigLo);     // Tuxintosh: the large reservations
  // Tuxintosh: the kept ranges of the shared cache are in the high range, which the page map
  // does not cover and which nothing but the cache and the commpage is mapped in. They stay
  // as they are, and the low range is emptied whole.
  while (nkept > 0 && kept[nkept - 1].lo >= kGuestHi) --nkept;
#endif
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      if (any_used(cur, kept[i].lo)) {
        mmap(reinterpret_cast<void*>(cur), kept[i].lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      clear_outside_nesting(cur, kept[i].lo);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < kGuestHi) {
    if (any_used(cur, kGuestHi)) {
      mmap(reinterpret_cast<void*>(cur), kGuestHi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    clear_outside_nesting(cur, kGuestHi);
  }
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  for (int i = 0; i < nkept; ++i)
    set_range((kept[i].lo - kGuestLo) / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  if (overlaps_ro_cache(addr, len)) g_ro_dirty.store(true, std::memory_order_relaxed);
}

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() { g_ro_dirty.store(false, std::memory_order_relaxed); }

// Tuxintosh: the bitmap covers the allocator's range. On x86_64 the guest has a second range
// (the shared region's, vm.h), whose addresses are fixed and never allocated.
static bool in_alloc_range(uint64_t addr, uint64_t len) {
  return addr >= kGuestLo && addr <= kGuestHi && len <= kGuestHi - addr;
}

void mark(uint64_t addr, uint64_t len, bool v) {
#ifdef __x86_64__
  if (in_host_tracked(addr, len)) { sparse_changed(); return; }  // Tuxintosh
#endif
  if (!in_alloc_range(addr, len)) return;  // Tuxintosh
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  set_range(p, n, v);
  if (!v) {
    if (g_alloc_cur == p + n) g_alloc_cur = p;
    if (g_heap_cur == p + n) g_heap_cur = p;
  }
}

bool is_free(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len) || !in_alloc_range(addr, len)) return false;  // Tuxintosh: second test
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

// Tuxintosh: is_free and mark in one step, under the lock. With the two calls apart, a
// thread that allocated between them got the same pages: libmalloc of SWBBuildService grew a
// block in place with a fixed vm_map while another thread allocated, both owned the pages,
// and the release of the grown block took the other thread's memory away.
bool claim(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len) || !in_alloc_range(addr, len)) return false;
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  if (n == 0 || first_used_in_range(p, n) != UINT64_MAX) return false;
  set_range(p, n, true);
  return true;
}

uint64_t mapped_bytes() {
  constexpr uint64_t kNestingPages = (kNestingEnd - kNestingStart) / kPage;
  uint64_t used = g_used_pages.load(std::memory_order_relaxed);
  return (used > kNestingPages ? used - kNestingPages : 0) * kPage + sparse_bytes();
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align) {
  uint64_t n = round_up(len) / kPage;
  if (n == 0) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    uint64_t p = step == 1 ? from : (from + step - 1) / step * step;
    while (p + n <= to) {
#ifdef __x86_64__
      // An anywhere allocation can spill out of its preferred range. Skip
      // the remote arena even when a large aligned candidate straddles it.
      // Marking it in g_bits would count unpopulated pages as guest memory.
      constexpr auto remote_lo = (memobj::kRemoteLo - kGuestLo) / kPage;
      constexpr auto remote_hi = (memobj::kRemoteHi - kGuestLo) / kPage;
      static_assert(kDefaultRangeEnd <= memobj::kRemoteLo && memobj::kRemoteHi <= kHeapRangeLo);
      if (p < remote_hi && p + n > remote_lo) {
        p = (remote_hi + step - 1) / step * step;
        continue;
      }
#endif
      uint64_t w = p >> 6;
      uint64_t bit = p & 63;
      uint64_t rem = g_bits[w] >> bit;
      if (rem == (~0ull >> bit)) {
        uint64_t next_p = (w + 1) << 6;
        while (next_p + n <= to && g_bits[next_p >> 6] == ~0ull) next_p += 64;
        p = step == 1 ? next_p : (next_p + step - 1) / step * step;
        continue;
      }
      if (rem & 1) {
        uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
        p = step == 1 ? next_p : (next_p + step - 1) / step * step;
        continue;
      }
      uint64_t hit = first_used_in_range(p, n);
      if (hit == UINT64_MAX) {
        set_range(p, n, true);
        return kGuestLo + p * kPage;
      }
      uint64_t next_p = hit + 1;
      p = step == 1 ? next_p : (next_p + step - 1) / step * step;
    }
    return UINT64_MAX;
  };
  uint64_t h = hint < kGuestLo ? 0 : (round_down(hint) - kGuestLo) / kPage;
  uint64_t top = kPages;
  uint64_t* cur = hint == kAllocHint ? &g_alloc_cur : (hint == kHeapRangeLo ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? (kDefaultRangeEnd - kGuestLo) / kPage
                   : (hint == kHeapRangeLo ? (kHeapRangeHi - kGuestLo) / kPage : top);
  uint64_t r = UINT64_MAX;
  if (cur && *cur >= h && *cur < pref_hi) {
    r = search(*cur, pref_hi);
    if (r == UINT64_MAX && *cur > h) {
      uint64_t wrap_hi = *cur + n < pref_hi ? *cur + n : pref_hi;
      r = search(h, wrap_hi);
    }
  } else {
    r = search(h, pref_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h) r = search(0, h + n < top ? h + n : top);
  if (r == UINT64_MAX) return 0;
  if (cur) {
    uint64_t end_p = (r - kGuestLo) / kPage + n;
    if (end_p >= h && end_p <= pref_hi) *cur = end_p;
  }
  return r;
}

void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
#ifdef __x86_64__
  if (in_host_tracked(addr, len)) {  // Tuxintosh: not reserved, so given back to the host
    if (!munmap(reinterpret_cast<void*>(addr), len)) sparse_changed();  // Tuxintosh
    return;
  }
#endif
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
}

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

#ifdef __x86_64__
static uint64_t map_big(uint64_t hint, uint64_t len, uint64_t align, int prot);
#endif

int map_anon(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  uint64_t len = round_up(size);
  if (!len) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t addr = *addr_io;
  uint64_t align = kPage;
  if (mask >= kPage) align = mask + 1;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    bool heap = is_heap_tag(flags >> 24);
#ifdef __x86_64__
    // Tuxintosh: XNU for x86_64 has one range for all allocations. A process of the iOS
    // simulator maps several hundred libraries one by one (it has no shared cache) and
    // needs more than the 12 GiB below kDefaultRangeEnd. So an allocation that finds no
    // place in its range takes one in the rest of the low range.
    uint64_t lo = kGuestLo, hi = kGuestHi;
    // The low allocator aligns page indices relative to kGuestLo. An
    // alignment larger than that base requires absolute-address alignment.
    // A sparse reservation may also be larger than the entire low range.
    const uint64_t effective_mask = mask | (kPage - 1);
    if (effective_mask == UINT64_MAX || (effective_mask & (effective_mask + 1))) return 4;
    align = effective_mask + 1;
    const bool need_large = align > kGuestLo || len > hi - lo || in_big(addr, len);
#else
    uint64_t lo = heap ? kHeapRangeLo : kGuestLo, hi = heap ? kHeapRangeHi : kDefaultRangeEnd;
#endif
    uint64_t hint = (addr >= lo && addr < hi) ? addr : (heap ? kHeapRangeLo : kAllocHint);
#ifdef __x86_64__
    addr = need_large ? 0 : allocate(len, hint, align);
    if (!addr && (need_large || len >= (1ull << 30))) {
      // Atomically claim an unused range with the requested protections.
      // A failed hint must never replace an existing mapping.
      addr = map_big(*addr_io, len, align, prot);
      ILOG(kVm, "vm_map large %#llx+%#llx mask %#llx flags %#x prot %d",
           (unsigned long long)addr, (unsigned long long)len, (unsigned long long)mask, flags, prot);
      if (!addr) return 3;  // KERN_NO_SPACE
      *addr_io = addr;
      return 0;
    }
#else
    addr = allocate(len, hint, align);
#endif
    if (addr && (addr < lo || addr + len > hi)) {  // spilled out of its range
      mark(addr, len, false);
      addr = 0;
    }
    if (!addr) return 3;  // KERN_NO_SPACE
  } else if (addr < kGuestLo || (addr & (kPage - 1))) {
    return 1;  // KERN_INVALID_ADDRESS
#ifdef __x86_64__
  } else if (in_host_tracked(addr, len)) {
    // Tuxintosh: a region of the nano allocator, at the address it names (vm.h), or a place
    // in the range for large reservations. The host
    // kernel refuses a place that is taken, unless the caller asks to overwrite.
    const int fixed = (flags & 0x4000) ? MAP_FIXED : MAP_FIXED_NOREPLACE;
    void* at = reinterpret_cast<void*>(addr);
    // Tuxintosh: use the actual host flags and advise only after exact placement.
    const int map_flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | fixed;
    if (mmap(at, len, prot, map_flags, -1, 0) != at) return 3;
#ifdef __linux__
    nano_hint::mapped(at, len, prot, map_flags);
#endif
    // Tuxintosh: retire any snapshot hint covered by a successful
    // overwrite. A rejected fixed-address request must keep the old hint.
    if (flags & 0x4000) memobj::on_unmap(addr, len);
    sparse_changed();  // Tuxintosh: fixed sparse mapping or replacement
    *addr_io = addr;
    ILOG(kVm, "vm_map nano %#llx+%#llx flags %#x prot %d", (unsigned long long)addr, (unsigned long long)len,
         flags, prot);
    return 0;
#endif
  } else if (!range_in_guest(addr, len)) {
    return 3;  // KERN_NO_SPACE (e.g. macOS libmalloc 40-bit fixed pointer-range probe)
  } else if (!(flags & 0x4000) && !claim(addr, len)) {  // Tuxintosh: claim, not is_free
    return 3;
  }
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  memobj::on_unmap(addr, len);
  if (mmap(reinterpret_cast<void*>(addr), len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    if (!(flags & 0x4000)) mark(addr, len, false);  // Tuxintosh: the claim of a fixed map
    return 3;
  }
  mark(addr, len, true);
  *addr_io = addr;
  ILOG(kVm, "vm_map anon %#llx+%#llx flags %#x prot %d", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

#ifdef __x86_64__
// Tuxintosh: see vm.h. The host kernel is the allocator of this range: a mapping with
// MAP_FIXED_NOREPLACE succeeds only at a free place.
uint64_t reserve_big(uint64_t hint, uint64_t len, uint64_t align) {
  return map_big(hint, len, align, PROT_NONE);
}

static uint64_t map_big(uint64_t hint, uint64_t len, uint64_t align, int prot) {
  len = round_up(len);
  if (!len || len > kBigHi - kBigLo || align < kPage || align >= kBigHi ||
      (align & (align - 1))) return 0;
  auto claim = [len, prot](uint64_t at) {
    void* want = reinterpret_cast<void*>(at);
    void* got = mmap(want, len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == want) { sparse_changed(); return true; }  // Tuxintosh
    if (got != MAP_FAILED) munmap(got, len);
    return false;
  };
  if (hint && !(hint & (align - 1)) && in_big(hint, len) && claim(hint)) return hint;
  // From the bottom up, in steps that are at least the length and at least 1 GiB, so that a
  // full range costs a few thousand host calls at most.
  uint64_t step = (len + align - 1) / align * align;
  const uint64_t gib = 1ull << 30;
  if (step < gib) step = (gib + align - 1) / align * align;
  for (uint64_t at = (kBigLo + align - 1) / align * align; in_big(at, len); at += step)
    if (claim(at)) return at;
  return 0;
}
#endif

int protect(uint64_t a, uint64_t size, int prot) {
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!len) return 0;
  if (!range_in_guest(addr, len)) return 1;
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  memobj::on_protect(addr, len, prot);
  return mprotect(reinterpret_cast<void*>(addr), len, prot) == 0 ? 0 : 2;  // KERN_PROTECTION_FAILURE
}

int deallocate(uint64_t a, uint64_t size) {
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (len && range_in_guest(addr, len)) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n) {
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  memobj::prepare_write(page, len);
  note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (mprotect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    mprotect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (mprotect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::mutex g_share_lock;  // one make_shareable at a time
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

bool pwrite_all(int fd, const uint8_t* buf, size_t len, uint64_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = pwrite(fd, buf + done, len - done, static_cast<off_t>(off + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

enum class ShareSource { kAlreadyShared, kPrivateAnon, kOther };

// Inspects /proc/self/maps under g_share_lock to verify what backs [addr, addr + len) right now:
// another concurrent remap may already have turned the range into a shared memfd mapping (whose
// fresh PTEs are not faulted in yet, so skipping absent PTEs would lose data), or part of the
// range may be file-backed.
ShareSource classify_share_source(uint64_t addr, uint64_t len) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ShareSource::kOther;
  const uint64_t end = addr + len;
  uint64_t covered = addr;
  bool all_private_anon = true;
  bool already_shared = false;
  bool done = false;
  char chunk[4096];
  char line[1024];
  size_t ll = 0;
  auto parse_line = [&]() {
    line[ll] = '\0';
    ll = 0;
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    int pos = 0;
    if (sscanf(line, "%llx-%llx %7s %*x %*s %*s%n", &lo, &hi, perms, &pos) < 3) return;
    if (hi <= covered) return;
    if (lo > covered) {
      all_private_anon = false;
      done = true;
      return;
    }
    if (lo <= addr && end <= hi && perms[3] == 's' && perms[0] == 'r') {
      already_shared = true;
      done = true;
      return;
    }
    const char* p = line + pos;
    while (*p == ' ' || *p == '\t') ++p;
    const bool anon = (*p == '\0' || *p == '[');
    if (perms[3] != 'p' || perms[0] != 'r' || !anon) {
      all_private_anon = false;
      done = true;
      return;
    }
    covered = hi < end ? hi : end;
    if (covered >= end) done = true;
  };
  for (;;) {
    ssize_t got = read(fd, chunk, sizeof chunk);
    if (got < 0) {
      if (errno == EINTR) continue;
      all_private_anon = false;
      break;
    }
    if (got == 0) break;
    for (ssize_t i = 0; i < got && !done; ++i) {
      if (chunk[i] != '\n') {
        if (ll < sizeof line - 1) line[ll++] = chunk[i];
        continue;
      }
      parse_line();
    }
    if (done) break;
  }
  if (!done && ll > 0) parse_line();
  close(fd);
  if (already_shared) return ShareSource::kAlreadyShared;
  return (all_private_anon && covered >= end) ? ShareSource::kPrivateAnon : ShareSource::kOther;
}

// Copies only populated (present or swap-backed) host pages of private anonymous [addr, addr+len)
// into `fd` via /proc/self/pagemap so untouched pages stay sparse in the memfd while zram-swapped
// pages are still faulted in and preserved. Returns false if pagemap cannot be read.
bool copy_populated_pages(int fd, uint64_t addr, uint64_t len) {
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const uint64_t hpage = hpage_raw > 0 ? static_cast<uint64_t>(hpage_raw) : 4096ull;
  if (len < 4 * kPage || ((addr | len) & (hpage - 1)) != 0) return false;
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) return false;

  constexpr size_t kBatch = 2048;
  constexpr uint64_t kPresentOrSwap = (1ull << 63) | (1ull << 62);
  uint64_t entries[kBatch];
  const uint64_t total_pages = len / hpage;

  for (uint64_t base = 0; base < total_pages;) {
    const size_t batch = static_cast<size_t>(total_pages - base < kBatch ? total_pages - base : kBatch);
    const size_t want_bytes = batch * sizeof(uint64_t);
    const uint64_t pm_off = ((addr / hpage) + base) * sizeof(uint64_t);
    size_t got_bytes = 0;
    while (got_bytes < want_bytes) {
      ssize_t r = pread(pm, reinterpret_cast<uint8_t*>(entries) + got_bytes, want_bytes - got_bytes,
                        static_cast<off_t>(pm_off + got_bytes));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) {
        close(pm);
        return false;
      }
      got_bytes += static_cast<size_t>(r);
    }

    size_t i = 0;
    while (i < batch) {
      if ((entries[i] & kPresentOrSwap) == 0) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < batch && (entries[j] & kPresentOrSwap) != 0) ++j;
      const uint64_t off = (base + i) * hpage;
      const size_t chunk = (j - i) * static_cast<size_t>(hpage);
      if (!pwrite_all(fd, reinterpret_cast<const uint8_t*>(addr + off), chunk, off)) {
        for (uint64_t o = off; o < off + chunk; o += hpage)
          (void)!pwrite(fd, reinterpret_cast<const void*>(addr + o), static_cast<size_t>(hpage),
                        static_cast<off_t>(o));
      }
      i = j;
    }
    base += batch;
  }
  close(pm);
  return true;
}

}  // namespace

bool make_shareable(uint64_t addr, uint64_t len, int prot, int fd) {
  memobj::prepare_write(addr, len);
  memobj::forget_region(addr, len);
  note_ro_cache_write(addr, len);
  std::lock_guard<std::mutex> hold(g_share_lock);
  const ShareSource kind = classify_share_source(addr, len);
  if (kind == ShareSource::kAlreadyShared) return true;
  void* at = reinterpret_cast<void*>(addr);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Read-only while its bytes move, so they are the same in the file as in the memory it
  // replaces.
  mprotect(at, len, PROT_READ);
  const bool sparse_ok = (kind == ShareSource::kPrivateAnon) && copy_populated_pages(fd, addr, len);
  if (!sparse_ok &&
      !pwrite_all(fd, static_cast<const uint8_t*>(at), static_cast<size_t>(len), 0)) {
    // Some of it cannot be read: page by page, and such a page stays zero.
    for (uint64_t o = 0; o < len; o += kPage)
      (void)!pwrite(fd, reinterpret_cast<void*>(addr + o), kPage, static_cast<off_t>(o));
  }
  const bool ok = mmap(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  if (!ok) mprotect(at, len, prot);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  return ok;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  return mremap(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                reinterpret_cast<void*>(dst)) != MAP_FAILED;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait(&g_holding, 1, 100 * 1000000ll);
  // One taken while the range was held; a fault there long after it is another matter.
  return monotonic_ns() - g_released_ns.load() < 2 * 1000000000ll;
}

}  // namespace idroid::vm
