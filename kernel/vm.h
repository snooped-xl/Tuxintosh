// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's address space: the iOS user range, reserved in the host process at start,
// at the addresses the guest knows. Guest pages are 16 KiB (iOS); the host may use 4 KiB.
#pragma once
#include <cstddef>
#include <cstdint>
#include <sys/types.h>  // Tuxintosh: pid_t

namespace idroid::vm {

#ifdef __x86_64__
// Tuxintosh: macOS for x86_64. Pages are 4 KiB, as the host's. The allocator's range (programs,
// stacks, heaps) is the low one, as on arm64; the shared region and the commpage are far
// above it, in the high range that arch/x86_64/start.c reserves (TUXINTOSH_HIGH_LO): fixed
// addresses the allocator never gives out. Both ranges are the guest's (in_guest).
inline constexpr uint64_t kPage = 0x1000;
inline constexpr uint64_t kGuestLo = 0x100000000ull;    // 4 GiB: end of __PAGEZERO
inline constexpr uint64_t kGuestHi = 0x1800000000ull;   // 96 GiB
inline constexpr uint64_t kHighLo = 0x7FF800000000ull;  // SHARED_REGION_BASE_X86_64
inline constexpr uint64_t kHighHi = 0x7FFFFFFFF000ull;  // the end of Linux's user range
inline constexpr uint64_t kSharedRegionBase = kHighLo;
inline constexpr uint64_t kCommpage = 0x7FFFFFE00000ull;  // _COMM_PAGE64_BASE_ADDRESS
// No nesting area in the low range: an empty one at its end.
inline constexpr uint64_t kNestingStart = kGuestHi;
inline constexpr uint64_t kNestingEnd = kGuestHi;
inline constexpr uint64_t kDefaultRangeEnd = 0x400000000ull;
inline constexpr uint64_t kHeapRangeLo = 0x500000000ull;
inline constexpr uint64_t kHeapRangeHi = 0x780000000ull;
inline constexpr uint64_t kAllocHint = 0x310000000ull;
bool is_heap_tag(uint32_t tag);

inline uint64_t round_up(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }
inline uint64_t round_down(uint64_t v) { return v & ~(kPage - 1); }
// The nano allocator of libmalloc keeps its regions at a fixed place: 512 MiB each, from
// NANOZONE_BASE_REGION_ADDRESS up (libmalloc, nanov2_malloc.h: the signature 6 in the bits
// from 44). It maps each one with a fixed address and gives the allocator up if that
// fails ("nano zone abandoned due to inability to reserve vm space"). The range is the
// guest's too. Nothing is reserved in it and the page map does not cover it: the host
// kernel says what is mapped there.
inline constexpr uint64_t kNanoLo = 0x600000000000ull;
inline constexpr uint64_t kNanoHi = 0x600800000000ull;  // 64 regions
inline bool in_nano(uint64_t a, uint64_t len) { return a >= kNanoLo && a <= kNanoHi && len <= kNanoHi - a; }
// The range for large reservations of addresses, from 1 TiB to 5 TiB. A process of Chromium
// reserves several blocks of 16 GiB and 32 GiB with no access (the pools of PartitionAlloc,
// the cage of V8), and the low range (92 GiB) cannot hold them. An anonymous mmap of 1 GiB
// or more with no fixed address gets its place here (reserve_big). The hints of
// PartitionAlloc are in this range (a multiple of 32 GiB above 1 TiB), so a free hinted
// address is given as on macOS. As in the nano range, nothing is reserved here and the page
// map does not cover it: the host kernel says what is mapped.
inline constexpr uint64_t kBigLo = 0x010000000000ull;
inline constexpr uint64_t kBigHi = 0x050000000000ull;
inline bool in_big(uint64_t a, uint64_t len) { return a >= kBigLo && a <= kBigHi && len <= kBigHi - a; }
// The ranges that the host kernel keeps the map of (no reservation, no page map).
inline bool in_host_tracked(uint64_t a, uint64_t len) { return in_nano(a, len) || in_big(a, len); }
inline bool in_guest(uint64_t a) {
  return (a >= kGuestLo && a < kGuestHi) || (a >= kHighLo && a < kHighHi) || (a >= kNanoLo && a < kNanoHi) ||
         (a >= kBigLo && a < kBigHi);
}
inline bool range_in_guest(uint64_t a, uint64_t len) {
  return (a >= kGuestLo && a <= kGuestHi && len <= kGuestHi - a) ||
         (a >= kHighLo && a <= kHighHi && len <= kHighHi - a) || in_host_tracked(a, len);
}
// Reserves len bytes with no access in the range for large reservations and returns the
// address, or 0. It gives `hint` if that is in the range, has the alignment and is free.
// align is a power of two >= kPage.
uint64_t reserve_big(uint64_t hint, uint64_t len, uint64_t align);
#else
inline constexpr uint64_t kPage = 0x4000;
inline constexpr uint64_t kGuestLo = 0x100000000ull;    // 4 GiB: end of __PAGEZERO
// WebKit needs a contiguous 32 GiB mmap for Gigacage. The fixed 34–50 GiB
// reservation splits the address space below the commpages.
inline constexpr uint64_t kGuestHi = 0x1800000000ull;   // 96 GiB
inline constexpr uint64_t kSharedRegionBase = 0x180000000ull;
inline constexpr uint64_t kCommpage = 0xFFFFFC000ull;
inline constexpr uint64_t kCommpageRo = 0xFFFFF4000ull;
inline constexpr uint64_t kNestingStart = 0xFC0000000ull;
inline constexpr uint64_t kNestingEnd = 0x1000000000ull;
// iOS user ranges (CONFIG_MAP_RANGES): allocations tagged with a heap VM tag
// (malloc's small/large/tiny/..., IOSurface, CoreGraphics, ...) go to the heap range;
// everything else to the default range. vm.malloc_ranges reports the holes.
inline constexpr uint64_t kDefaultRangeEnd = 0x400000000ull;  // ~ARM64_MAX_OFFSET_DEVICE_LARGE
inline constexpr uint64_t kHeapRangeLo = 0x500000000ull;   // 10 GiB data range, as XNU carves it
inline constexpr uint64_t kHeapRangeHi = 0x780000000ull;
inline constexpr uint64_t kAllocHint = 0x310000000ull;     // default range, above the cache
bool is_heap_tag(uint32_t tag);

inline uint64_t round_up(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }
inline uint64_t round_down(uint64_t v) { return v & ~(kPage - 1); }
inline bool in_guest(uint64_t a) { return a >= kGuestLo && a < kGuestHi; }
inline bool range_in_guest(uint64_t a, uint64_t len) {
  return a >= kGuestLo && a <= kGuestHi && len <= kGuestHi - a;
}
#endif

// Tuxintosh: the end of the low range, for code of later iDroid commits that asks for it
// (iDroid 5ebd970 makes it depend on the guest there). Fixed here.
inline uint64_t guest_hi() { return kGuestHi; }

// Reserves the whole range PROT_NONE. Called once, before anything else maps.
void reserve_all();

// Tuxintosh: fork with a consistent, unlocked-on-return copy of the page map.
pid_t fork_with_map_lock();

// Drops every guest mapping and starts over (exec).
void reset();

struct Range { uint64_t lo, hi; };  // page-aligned [lo, hi)
// Drops every guest mapping except the sorted, non-overlapping `kept` ranges (inherited
// read-only shared cache segments) and starts over.
void reset_keeping(const Range* kept, int nkept);
// Registers the immutable read-only shared cache ranges so any subsequent write/unmap
// overlapping them forces a full remap on the next exec.
void set_ro_cache_ranges(const Range* ranges, int nranges);
void note_ro_cache_write(uint64_t addr, uint64_t len);
bool ro_cache_dirty();
void clear_ro_cache_dirty();

// Marks [addr, addr+len) used or free in the allocator (no host mapping change).
void mark(uint64_t addr, uint64_t len, bool used);
bool is_free(uint64_t addr, uint64_t len);
// Tuxintosh: true and the pages marked as used if all of [addr, addr+len) was free, in one
// step under the lock of the page bitmap.
bool claim(uint64_t addr, uint64_t len);
// Guest virtual bytes currently mapped (excluding the unused PROT_NONE reservation).
uint64_t mapped_bytes();

// Finds a free, page-aligned range of len bytes at or above hint (first fit), marks it
// used and returns it; 0 if none. align is a power of two >= kPage.
uint64_t allocate(uint64_t len, uint64_t hint = kAllocHint, uint64_t align = kPage);

// Returns a range to PROT_NONE reservation and marks it free.
void release(uint64_t addr, uint64_t len);

// mach_vm_allocate / mach_vm_map of anonymous memory. *addr in/out; flags are VM_FLAGS_*
// (ANYWHERE 0x1, OVERWRITE 0x4000); mask is the alignment mask. Returns a kern_return_t.
int map_anon(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, int prot);
int protect(uint64_t addr, uint64_t size, int prot);
int deallocate(uint64_t addr, uint64_t size);

// Writes n bytes over executable guest code and leaves the pages readable and executable.
// In place where the host lets a mapping be writable and executable at once; else the
// pages become memory of the process's own with the same bytes, put there in one step
// (other threads may be running in them). False if neither can be done.
bool write_code(uint64_t addr, const void* bytes, size_t n);

// Makes the private anonymous memory [addr, addr + len) memory that can be mapped a second
// time (share_at): its bytes go into a memory file, which takes their place at the same
// addresses with protection `prot`. Threads that write there meanwhile wait (their write
// faults are held: write_held), so no write is lost. The caller lends a new, empty,
// pre-sized memory-entry file and keeps it pinned through share_at.
bool make_shareable(uint64_t addr, uint64_t len, int prot, int fd);
// Maps the shared memory at [src, src + len) (one host mapping) again at dst, over what is
// there: the same pages at both. False if src is not shared memory.
bool share_at(uint64_t src, uint64_t len, uint64_t dst);
// In the fault handler: whether a write fault at `addr` is one make_shareable caused. It
// returns once the memory is writable again, and the instruction is to be run again.
bool write_held(uint64_t addr);

}  // namespace idroid::vm
