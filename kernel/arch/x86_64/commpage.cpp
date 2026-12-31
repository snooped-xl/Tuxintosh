// SPDX-License-Identifier: GPL-3.0-or-later

// The commpage on x86_64: the page of kernel data at 0x7FFFFFE00000 that libsystem reads
// without a system call. The x86_64 form of iDroid kernel/commpage.cpp, which stays in the
// tree as the reference and is not built.
//
// The field offsets and the capability bits are those of XNU's osfmk/i386/cpu_capabilities.h
// (_COMM_PAGE_* and kHas*), the interface between the kernel and libsystem. The code is new.
//
// Not filled yet (PLAN.md, phase 3):
//   - the signature (0x000): the header gives 16 bytes and no value
//   - the processor family (0x040): which family a translated process sees is not known yet
//   - the text page at +0x1000 (the preemption-free zone of the atomic queues)
#include "commpage.h"
#include "pc_hardware.h"  // Tuxintosh

#include <cpuid.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <cstring>
#include <ctime>

#include "log.h"
#include "vm.h"

namespace idroid::commpage {

namespace {

uint64_t tsc() {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return (static_cast<uint64_t>(hi) << 32) | lo;
}

uint64_t monotonic_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// mach_absolute_time on x86_64 counts nanoseconds, and libsystem computes it from the
// processor's time stamp counter with the page's nanotime fields:
//   ns_base + (((tsc - tsc_base) * scale) >> 32)
// The kernel computes the same, so both agree on every deadline. The base is measured once,
// when ikernel starts, before the first fork: every process of a system inherits it.
// Needs a counter that runs at one rate on all processors (constant_tsc, nonstop_tsc), at
// 1 GHz or more (a slower one needs a scale over 32 bits, which the page cannot hold).
struct Base {
  uint64_t tsc_base;
  uint64_t ns_base;
  uint32_t scale;
};

Base measure() {
  const uint64_t t0 = monotonic_ns(), c0 = tsc();
  uint64_t t1 = t0, c1 = c0;
  while (t1 - t0 < 20000000ull) {  // 20 ms
    t1 = monotonic_ns();
    c1 = tsc();
  }
  const unsigned __int128 scale = (static_cast<unsigned __int128>(t1 - t0) << 32) / (c1 - c0);
  return Base{c1, t1, scale > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(scale)};
}

const Base g_base = measure();

template <typename T>
void put(uint8_t* page, uint32_t off, T v) {
  memcpy(page + off, &v, sizeof v);
}

uint64_t g_cpu_capabilities = 0;  // Tuxintosh: shared source for sysctl and commpage

// Verify XCR0 enables XMM (bit 1) and YMM (bit 2) state before advertising AVX/AVX2/FMA/F16C.
bool xcr0_avx_enabled() {
  uint32_t xlo = 0, xhi = 0;
  __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
  return (xlo & 0x6u) == 0x6u;
}

// The kHas* bits, from CPUID.
uint64_t capabilities(int ncpu) {
  uint32_t a = 0, b = 0, c = 0, d = 0;
  uint64_t caps = 0x80 /* kFastThreadLocalStorage */ | 0x200 /* k64Bit */ | 0x20 /* kCache64 */;
  __get_cpuid(1, &a, &b, &c, &d);
  if (d & (1u << 23)) caps |= 0x1;          // MMX
  if (d & (1u << 25)) caps |= 0x2;          // SSE
  if (d & (1u << 26)) caps |= 0x4;          // SSE2
  if (c & (1u << 0)) caps |= 0x8;           // SSE3
  if (c & (1u << 9)) caps |= 0x100;         // supplemental SSE3
  if (c & (1u << 19)) caps |= 0x400;        // SSE4.1
  if (c & (1u << 20)) caps |= 0x800;        // SSE4.2
  if (c & (1u << 25)) caps |= 0x1000;       // AES
  const bool osxsave = (c & (1u << 27)) != 0;
  const bool avx = osxsave && (c & (1u << 28)) && xcr0_avx_enabled();  // AVX + OS saves YMM state
  if (avx) caps |= 0x01000000;
  if (c & (1u << 30)) caps |= 0x02000000;   // RDRAND
  if (avx && (c & (1u << 29))) caps |= 0x04000000;  // F16C
  if (avx && (c & (1u << 12))) caps |= 0x10000000;  // FMA
  if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
    if (b & (1u << 9)) caps |= 0x08000000;          // enhanced rep movsb/stosb
    if (avx && (b & (1u << 5))) caps |= 0x20000000; // AVX2
    if (b & (1u << 3)) caps |= 0x40000000;          // BMI1
    if (b & (1u << 8)) caps |= 0x80000000ull;       // BMI2
    if (b & (1u << 19)) caps |= 0x400000000ull;     // ADX
    if (b & (1u << 18)) caps |= 0x800000000ull;     // RDSEED
    // Never: RTM, HLE, MPX, SGX. AVX-512: not until the signal frames save its state.
  }
  if (ncpu == 1) caps |= 0x8000;  // kUP
  caps |= static_cast<uint64_t>(ncpu & 0xFF) << 16;  // kNumCPUs
  return caps;
}

}  // namespace

bool cpu_has(uint64_t mask) { return (g_cpu_capabilities & mask) != 0; }

uint64_t frequency() { return kFrequency; }

uint64_t absolute_time() {
  const unsigned __int128 delta = tsc() - g_base.tsc_base;
  return g_base.ns_base + static_cast<uint64_t>((delta * g_base.scale) >> 32);
}

void install() {
  // In the high range, which arch/x86_64/start.c reserved: mapped over the reservation.
  auto* p = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(vm::kCommpage), vm::kPage, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
  if (p == MAP_FAILED) fatal("commpage map failed");
  int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
  if (ncpu > 255) ncpu = 255;
  if (ncpu < 1) ncpu = 1;
  const uint64_t caps = capabilities(ncpu);
  g_cpu_capabilities = caps;
  struct sysinfo si;
  sysinfo(&si);
  const uint64_t mem = tuxintosh::pc::memory(static_cast<uint64_t>(si.totalram) * si.mem_unit);

  put<uint64_t>(p, 0x010, caps);                         // _COMM_PAGE_CPU_CAPABILITIES64
  put<uint16_t>(p, 0x01E, 14);                           // _COMM_PAGE_VERSION
  put<uint32_t>(p, 0x020, static_cast<uint32_t>(caps));  // the first 32 bits again (0x022: the CPU count)
  put<uint16_t>(p, 0x026, 64);                           // cache line size
  put<uint8_t>(p, 0x034, static_cast<uint8_t>(ncpu));    // active
  put<uint8_t>(p, 0x035, static_cast<uint8_t>(tuxintosh::pc::physical(ncpu)));    // physical
  put<uint8_t>(p, 0x036, static_cast<uint8_t>(ncpu));    // logical
  put<uint8_t>(p, 0x037, 1);                             // clusters
  put<uint64_t>(p, 0x038, mem);
  put<uint8_t>(p, 0x04D, 12);                            // kernel page shift
  put<uint8_t>(p, 0x04E, 12);                            // user page shift
  put<uint64_t>(p, 0x050, g_base.tsc_base);              // nanotime: _NT_TSC_BASE
  put<uint32_t>(p, 0x058, g_base.scale);                 //   _NT_SCALE
  put<uint32_t>(p, 0x05C, 0);                            //   _NT_SHIFT
  put<uint64_t>(p, 0x060, g_base.ns_base);               //   _NT_NS_BASE
  put<uint32_t>(p, 0x068, 1);                            //   _NT_GENERATION: valid, never changes
  put<uint64_t>(p, 0x0C0, 0);                            // continuous time = absolute time (no sleep)
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  const uint64_t wall_us = static_cast<uint64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
  put<uint64_t>(p, 0x0C8, wall_us - absolute_time() / 1000);  // boot time
  // The gettimeofday data (_COMM_PAGE_NEWTIMEOFDAY_DATA, 0x0D0): the absolute time of a time
  // stamp, its wall clock time as seconds and a 64-bit fraction, the fraction of a second
  // that one tick is, and for how many ticks the stamp is good. __commpage_gettimeofday of
  // libsystem_kernel computes seconds:fraction = stamp + scale * (now - tick). With a tick
  // of 0 or an old stamp it makes the system call. Chromium asks for the time some hundred
  // thousand times in a minute, and each call was a trap.
  // XNU writes a new stamp at each clock update. This page is private to the process and
  // nothing writes it again, so the stamp never gets old. A step of the host clock after
  // the start of a process does not reach that process.
  const uint64_t t0 = absolute_time();
  clock_gettime(CLOCK_REALTIME, &now);
  const uint64_t t1 = absolute_time();
  const uint64_t scale = 18446744073ull;  // 2^64 / 10^9: a tick is one nanosecond
  put<uint64_t>(p, 0x0D0, t0 + (t1 - t0) / 2);                             // TimeStamp_tick
  put<uint64_t>(p, 0x0D8, static_cast<uint64_t>(now.tv_sec));              // TimeStamp_sec
  put<uint64_t>(p, 0x0E0, static_cast<uint64_t>(now.tv_nsec) * scale);     // TimeStamp_frac
  put<uint64_t>(p, 0x0E8, scale);                                          // Ticks_scale
  put<uint64_t>(p, 0x0F0, ~0ull);                                          // Ticks_per_sec: no end
  mprotect(p, vm::kPage, PROT_READ);
  ILOG(kLoad, "commpage caps %#llx ncpu %d mem %llu tsc scale %#x", (unsigned long long)caps, ncpu,
       (unsigned long long)mem, g_base.scale);
}

}  // namespace idroid::commpage
