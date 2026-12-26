// SPDX-License-Identifier: GPL-3.0-or-later

// Finds in the text of /proc/self/maps, taken in pieces, the first mapping that ends above an
// address and meets the guest range. The low PROT_NONE reservation hides
// holes. In the optional sparse arena an actual VMA is a mapping even
// when its current protection is PROT_NONE.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "vm.h"

namespace idroid::memobj {

class MapsReader {
 public:
  MapsReader(uint64_t at, uint64_t guest_lo, uint64_t guest_hi,
             uint64_t sparse_lo = 0, uint64_t sparse_hi = 0)
      : at_(at), glo_(guest_lo), ghi_(guest_hi), slo_(sparse_lo), shi_(sparse_hi) {}

  static MapsReader guest(uint64_t at) {
#ifdef __x86_64__
    return MapsReader(at, vm::kGuestLo, vm::guest_hi(), vm::kBigLo, vm::kBigHi);
#else
    return MapsReader(at, vm::kGuestLo, vm::guest_hi());
#endif
  }

  // The next `n` bytes of the text; true once the mapping is found (the fields below).
  bool take(const char* text, size_t n) {
    const char* end = text + n;
    // The line the last piece ended in.
    if (kept_) {
      const char* nl = static_cast<const char*>(memchr(text, '\n', n));
      const size_t more = nl ? static_cast<size_t>(nl - text) : n;
      keep(text, more);
      if (!nl) return false;
      const size_t len = kept_;
      kept_ = 0;
      if (line(line_, line_ + len)) return true;
      text = nl + 1;
    }
    while (text < end) {
      const char* nl = static_cast<const char*>(memchr(text, '\n', static_cast<size_t>(end - text)));
      if (!nl) {
        keep(text, static_cast<size_t>(end - text));
        return false;
      }
      if (line(text, nl)) return true;
      text = nl + 1;
    }
    return false;
  }

  uint64_t lo = 0, hi = 0, offset = 0;
  int prot = 0;  // as PROT_READ 1, PROT_WRITE 2, PROT_EXEC 4
  bool shared = false;

 private:
  void keep(const char* p, size_t n) {
    const size_t room = sizeof line_ - kept_;
    if (n > room) n = room;  // (a long path's end, which nothing here reads)
    memcpy(line_ + kept_, p, n);
    kept_ += n;
  }
  static uint64_t hex(const char*& p, const char* e) {
    uint64_t v = 0;
    for (; p < e; ++p) {
      if (*p >= '0' && *p <= '9') v = v << 4 | static_cast<uint64_t>(*p - '0');
      else if (*p >= 'a' && *p <= 'f') v = v << 4 | static_cast<uint64_t>(*p - 'a' + 10);
      else break;
    }
    return v;
  }
  // "LO-HI PERM OFFSET ..."
  bool line(const char* p, const char* e) {
    const uint64_t a = hex(p, e);
    if (p == e || *p++ != '-') return false;
    const uint64_t b = hex(p, e);
    if (b <= a || b <= at_) return false;
    // The two regions are disjoint. Do not include the intervening host
    // mappings or infer that an unrelated crossing VMA belongs to the guest.
    const bool sparse = a >= slo_ && b <= shi_;
    if (!sparse && (b <= glo_ || a >= ghi_ || at_ >= ghi_)) return false;
    if (e - p < 7 || *p++ != ' ') return false;
    const char* perm = p;
    if (!sparse && perm[0] == '-' && perm[1] == '-' && perm[2] == '-') return false;
    p += 5;
    lo = a < glo_ ? glo_ : a;
    hi = !sparse && b > ghi_ ? ghi_ : b;
    prot = (perm[0] == 'r' ? 1 : 0) | (perm[1] == 'w' ? 2 : 0) | (perm[2] == 'x' ? 4 : 0);
    shared = perm[3] == 's';
    offset = hex(p, e);
    return true;
  }

  const uint64_t at_, glo_, ghi_, slo_, shi_;
  char line_[256];
  size_t kept_ = 0;
};

}  // namespace idroid::memobj
