// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: the processor number of the nano allocator, with no trap.
#include "sidt.h"

#include <cpuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vm.h"

namespace tuxintosh {
namespace {

template <typename T>
T get(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

// The length of the memory operand that starts with the ModRM byte at `p` (ModRM, SIB and
// displacement), or 0 for a register operand.
size_t operand_len(const uint8_t* p) {
  const uint8_t modrm = p[0], mod = modrm >> 6, rm = modrm & 7;
  if (mod == 3) return 0;
  size_t n = 1;
  if (rm == 4) {  // SIB
    const uint8_t base = p[1] & 7;
    ++n;
    if (mod == 0 && base == 5) n += 4;
  } else if (mod == 0 && rm == 5) {
    n += 4;  // RIP-relative
  }
  if (mod == 1) n += 1;
  if (mod == 2) n += 4;
  return n;
}

// True when one of the next bytes after `end` starts the same memory operand again (with any
// register field): the read of the stored limit. This keeps the scan away from bytes that
// only look like a `sidt` inside another instruction.
bool read_follows(const uint8_t* op, size_t len, const uint8_t* end, const uint8_t* limit) {
  for (const uint8_t* q = end; q < end + 12 && q + len <= limit; ++q)
    if ((q[0] & 0xc7) == (op[0] & 0xc7) && memcmp(q + 1, op + 1, len - 1) == 0) return true;
  return false;
}

// True when rdpid gives a processor number that the guest can use as an index: the host has
// the instruction, Linux keeps the number in TSC_AUX (bits 0 to 11, the node above), and each
// possible processor number is below the count that the guest sees (hw.ncpu, the commpage).
// Some sites index an array of that size with the number and no range test.
bool cpuinfo_has_flag(const char* flag) {
  FILE* f = fopen("/proc/cpuinfo", "re");
  if (!f) return false;
  char line[2048];
  const size_t flen = strlen(flag);
  bool found = false;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "flags", 5) != 0) continue;
    const char* colon = strchr(line, ':');
    if (!colon) continue;
    const char* p = colon + 1;
    while (*p) {
      while (*p == ' ' || *p == '\t' || *p == '\n') ++p;
      const char* start = p;
      while (*p && *p != ' ' && *p != '\t' && *p != '\n') ++p;
      if (static_cast<size_t>(p - start) == flen && memcmp(start, flag, flen) == 0) {
        found = true;
        break;
      }
    }
    break;
  }
  fclose(f);
  return found;
}

bool rdpid_usable() {
  static const bool usable = [] {
    if (getenv("TUXINTOSH_NO_RDPID")) return false;
    unsigned a, b, c, d;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(c & (1u << 22))) return false;
    // Also require RDTSCP (TSC_AUX support) and confirm Linux enabled rdpid in /proc/cpuinfo
    // so VMs/errata that mask TSC_AUX or trap rdpid never fault with SIGILL on first malloc.
    if (!__get_cpuid(0x80000001, &a, &b, &c, &d) || !(d & (1u << 27))) return false;
    if (!cpuinfo_has_flag("rdpid")) return false;
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu > 255) ncpu = 255;  // the commpage holds one byte
    FILE* f = fopen("/sys/devices/system/cpu/possible", "re");
    if (!f) return false;
    char line[256] = {};
    const bool read = fgets(line, sizeof line, f) != nullptr;
    fclose(f);
    if (!read) return false;
    // The highest number of the list ("0-19", "0,2-7").
    long high = -1;
    for (const char* p = line; *p;) {
      char* end;
      const long v = strtol(p, &end, 10);
      if (end == p) { ++p; continue; }
      if (v > high) high = v;
      p = end;
    }
    return high >= 0 && high < ncpu;
  }();
  return usable;
}

// Fills `n` bytes at `p` with long nops.
void nops(uint8_t* p, size_t n) {
  static const uint8_t k[5][5] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}, {0x0f, 0x1f, 0x40, 0x00},
                                  {0x0f, 0x1f, 0x44, 0x00, 0x00}};
  while (n) {
    const size_t m = n < 5 ? n : 5;
    memcpy(p, k[m - 1], m);
    p += m, n -= m;
  }
}

// True when `q` starts the memory operand `op` (`len` bytes) with any register field.
bool same_operand(const uint8_t* q, const uint8_t* op, size_t len) {
  return (q[0] & 0xc7) == (op[0] & 0xc7) && memcmp(q + 1, op + 1, len - 1) == 0;
}

// The rewrite with the true processor number, for the two forms of libsystem_malloc:
//   sidt m; mov m, r32                 -> rdpid r64; nops
//   sidt m; mov $imm, r32; and m, r32  -> rdpid r64; and $imm, r32; nops
// Returns the length of the rewritten code in `code`, or 0 for another form. `b` is the
// `sidt`, `op` its operand of `len` bytes, `limit` the end of the section.
size_t rdpid_form(const uint8_t* b, size_t len, const uint8_t* limit, uint8_t* code) {
  const uint8_t* op = b + 2;
  const uint8_t* q = op + len;
  size_t total = 0, at = 0;
  if (q + 1 + len <= limit && q[0] == 0x8b && same_operand(q + 1, op, len)) {
    const uint8_t r = (q[1] >> 3) & 7;
    code[0] = 0xf3, code[1] = 0x0f, code[2] = 0xc7, code[3] = static_cast<uint8_t>(0xf8 | r);
    at = 4;
    total = 2 + len + 1 + len;
  } else if (q + 6 + len <= limit && q[0] >= 0xb8 && q[0] <= 0xbf && q[5] == 0x23 &&
             ((q[6] >> 3) & 7) == q[0] - 0xb8 && same_operand(q + 6, op, len)) {
    const uint8_t r = q[0] - 0xb8;
    code[0] = 0xf3, code[1] = 0x0f, code[2] = 0xc7, code[3] = static_cast<uint8_t>(0xf8 | r);
    at = 4;
    if (r == 0) {
      code[at++] = 0x25;  // and $imm32, %eax
    } else {
      code[at++] = 0x81, code[at++] = static_cast<uint8_t>(0xe0 | r);  // and $imm32, r32
    }
    memcpy(code + at, q + 1, 4);
    at += 4;
    total = 2 + len + 5 + 1 + len;
  } else {
    return 0;
  }
  if (total < at) return 0;
  nops(code + at, total - at);
  return total;
}

}  // namespace

size_t rewrite_sidt(uint64_t image) {
  if (getenv("TUXINTOSH_NO_SIDT_REWRITE")) return 0;
  uint32_t mh[8];
  memcpy(mh, reinterpret_cast<const void*>(image), sizeof mh);
  if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) return 0;
  const uint8_t* cmds = reinterpret_cast<const uint8_t*>(image + 32);
  size_t sites = 0;
  for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
    const uint32_t cmd = get<uint32_t>(cmds + at), len = get<uint32_t>(cmds + at + 4);
    if (len < 8 || len > mh[5] - at) break;
    if (cmd == 0x19 && len >= 72 && (get<uint32_t>(cmds + at + 60) & 4)) {  // LC_SEGMENT_64, executable
      const uint32_t nsects = get<uint32_t>(cmds + at + 64);
      for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
        const uint8_t* sect = cmds + at + 72 + s * 80;
        const uint64_t saddr = get<uint64_t>(sect + 32), ssize = get<uint64_t>(sect + 40);
        if (!(get<uint32_t>(sect + 64) & 0x80000400u) || ssize < 16) continue;  // instructions
        const auto* b = reinterpret_cast<const uint8_t*>(saddr);
        const uint8_t* limit = b + ssize;
        for (uint64_t i = 0; i + 8 <= ssize; ++i) {
          // sidt m: 0F 01 /1 with a memory operand.
          if (b[i] != 0x0f || b[i + 1] != 0x01 || ((b[i + 2] >> 3) & 7) != 1) continue;
          const size_t op = operand_len(b + i + 2);
          if (!op || i + 2 + op > ssize || !read_follows(b + i + 2, op, b + i + 2 + op, limit)) continue;
          uint8_t code[32];
          const bool rex = i > 0 && (b[i - 1] & 0xf0) == 0x40;
          if (const size_t n = (rex || !rdpid_usable()) ? 0 : rdpid_form(b + i, op, limit, code)) {
            if (idroid::vm::write_code(saddr + i, code, n)) ++sites;
            i += n - 1;
            continue;
          }
          // and dword m, 0: 83 /4 ib. The same length, and the same end for a RIP-relative operand.
          code[0] = 0x83;
          memcpy(code + 1, b + i + 2, op);
          code[1] = static_cast<uint8_t>((code[1] & 0xc7) | (4 << 3));
          code[1 + op] = 0;
          if (idroid::vm::write_code(saddr + i, code, 2 + op)) ++sites;
          i += 1 + op;
        }
      }
    }
    at += len;
  }
  return sites;
}

}  // namespace tuxintosh
