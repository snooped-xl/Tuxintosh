// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#if defined(__x86_64__) && defined(__linux__)

#include <cstdint>
#include <cstring>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

// Async-signal-safe x86_64 SIGILL instruction compatibility handler.
// Emulates optional x86_64 instructions that can trap #UD (SIGILL, signal 4)
// on older Intel/AMD CPUs or restricted virtualized environments:
//   - rdpid r64 (f3 [REX] 0f c7 /7 mod=3)
//   - rdtscp (0f 01 f9)
//   - rdrand r16/r32/r64 ([66] [REX] 0f c7 /6 mod=3)
//   - rdseed r16/r32/r64 ([66] [REX] 0f c7 /7 mod=3)
//   - movbe r, m / movbe m, r ([66] [REX] 0f 38 f0 / f1)
//   - popcnt r, r/m (f3 [66] [REX] 0f b8 /r)
//   - adcx r, r/m (66 [REX] 0f 38 f6 /r) & adox r, r/m (f3 [REX] 0f 38 f6 /r)
//   - clflushopt m / clwb m (66 [REX] 0f ae /7, /6)
namespace tuxintosh::isa_x86 {

inline constexpr int kRegIndex[16] = {
    REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
    REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15,
};

inline uint64_t read_gpr(const greg_t* g, unsigned idx) {
  return static_cast<uint64_t>(g[kRegIndex[idx & 15u]]);
}

inline void write_gpr(greg_t* g, unsigned idx, uint64_t val, unsigned width) {
  const int slot = kRegIndex[idx & 15u];
  if (width == 8) {
    g[slot] = static_cast<greg_t>(val);
  } else if (width == 4) {
    g[slot] = static_cast<greg_t>(val & 0xFFFFFFFFull);  // x86-64 zero-extends 32-bit writes
  } else if (width == 2) {
    const uint64_t cur = static_cast<uint64_t>(g[slot]);
    g[slot] = static_cast<greg_t>((cur & ~0xFFFFull) | (val & 0xFFFFull));
  }
}

struct Operand {
  bool is_mem = false;
  unsigned reg = 0;       // GPR 0..15 when !is_mem
  uint64_t addr = 0;      // effective address when is_mem (finalized with next_rip if rip_rel)
  bool rip_rel = false;
  size_t consumed = 0;    // bytes consumed starting at ModRM
};

inline bool decode_modrm(const uint8_t* p, size_t avail, uint8_t rex, const greg_t* g, Operand& out) {
  if (avail < 1) return false;
  const uint8_t modrm = p[0];
  const unsigned mod = (modrm >> 6) & 3u;
  const unsigned rm = modrm & 7u;
  const unsigned rex_b = (rex & 1u) ? 8u : 0u;
  const unsigned rex_x = (rex & 2u) ? 8u : 0u;

  if (mod == 3u) {
    out.is_mem = false;
    out.reg = rm | rex_b;
    out.consumed = 1;
    return true;
  }

  out.is_mem = true;
  size_t pos = 1;
  uint64_t base_val = 0;
  uint64_t index_val = 0;
  bool need_disp32 = false;
  bool need_disp8 = (mod == 1u);
  if (mod == 2u) need_disp32 = true;

  if (rm == 4u) {
    if (pos >= avail) return false;
    const uint8_t sib = p[pos++];
    const unsigned scale = (sib >> 6) & 3u;
    const unsigned index = ((sib >> 3) & 7u) | rex_x;
    const unsigned base = (sib & 7u) | rex_b;
    if (index != 4u) index_val = read_gpr(g, index) << scale;
    if (mod == 0u && (base & 7u) == 5u) {
      need_disp32 = true;
    } else {
      base_val = read_gpr(g, base);
    }
  } else if (mod == 0u && rm == 5u) {
    out.rip_rel = true;
    need_disp32 = true;
  } else {
    base_val = read_gpr(g, rm | rex_b);
  }

  int64_t disp = 0;
  if (need_disp8) {
    if (pos + 1 > avail) return false;
    disp = static_cast<int8_t>(p[pos]);
    pos += 1;
  } else if (need_disp32) {
    if (pos + 4 > avail) return false;
    int32_t d32 = 0;
    memcpy(&d32, p + pos, 4);
    disp = d32;
    pos += 4;
  }

  out.addr = base_val + index_val + static_cast<uint64_t>(disp);
  out.consumed = pos;
  return true;
}

inline uint64_t bswap_width(uint64_t v, unsigned width) {
  if (width == 2) return __builtin_bswap16(static_cast<uint16_t>(v));
  if (width == 4) return __builtin_bswap32(static_cast<uint32_t>(v));
  return __builtin_bswap64(v);
}

inline bool fill_random(uint64_t& out) {
  out = 0;
  const long n = syscall(SYS_getrandom, &out, sizeof out, 1u /* GRND_NONBLOCK */);
  return n == static_cast<long>(sizeof out);
}

inline bool emulate(ucontext_t* uc,
                    bool (*read_bytes)(uint64_t addr, void* dst, size_t len),
                    bool (*write_bytes)(uint64_t addr, const void* src, size_t len) = nullptr) {
  if (!uc || !read_bytes) return false;
  auto* g = uc->uc_mcontext.gregs;
  const uint64_t pc = static_cast<uint64_t>(g[REG_RIP]);
  uint8_t buf[15] = {};
  size_t len = 15;
  while (len > 0 && !read_bytes(pc, buf, len)) --len;
  if (len < 2) return false;

  // Decode legacy prefixes (max 15 bytes per x86_64 instruction).
  bool p66 = false, pf2 = false, pf3 = false, p67 = false;
  size_t i = 0;
  while (i < len) {
    const uint8_t b = buf[i];
    if (b == 0x66) { p66 = true; ++i; }
    else if (b == 0xF2) { pf2 = true; ++i; }
    else if (b == 0xF3) { pf3 = true; ++i; }
    else if (b == 0x67) { p67 = true; ++i; }
    else if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65 || b == 0xF0) {
      // Do not emulate segment-overridden or LOCKed memory ops.
      return false;
    } else {
      break;
    }
  }
  if (p67) return false;  // 32-bit address-size override not expected in 64-bit Darwin code

  uint8_t rex = 0;
  if (i < len && (buf[i] & 0xF0u) == 0x40u) rex = buf[i++];
  if (i + 2 > len || buf[i] != 0x0F) return false;
  const uint8_t op2 = buf[i + 1];
  const unsigned rex_w = (rex & 8u) ? 1u : 0u;
  const unsigned rex_r = (rex & 4u) ? 8u : 0u;
  const unsigned rex_b = (rex & 1u) ? 8u : 0u;

  // 1. RDTSCP: 0F 01 F9 (no mandatory prefixes)
  if (!p66 && !pf2 && !pf3 && op2 == 0x01 && i + 3 <= len && buf[i + 2] == 0xF9) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    g[REG_RAX] = static_cast<greg_t>(lo);
    g[REG_RDX] = static_cast<greg_t>(hi);
    g[REG_RCX] = 0;  // CPU/node id 0 (matches sidt.cpp fallback)
    g[REG_RIP] = static_cast<greg_t>(pc + i + 3);
    return true;
  }

  // 2. RDPID / RDRAND / RDSEED: 0F C7 /6 or /7 with mod == 3
  if (op2 == 0xC7 && i + 3 <= len) {
    const uint8_t modrm = buf[i + 2];
    const unsigned mod = (modrm >> 6) & 3u;
    const unsigned reg_ext = (modrm >> 3) & 7u;
    const unsigned dst = (modrm & 7u) | rex_b;
    if (mod == 3u) {
      // RDPID r64: F3 [REX] 0F C7 /7
      if (pf3 && !p66 && !pf2 && reg_ext == 7u) {
        write_gpr(g, dst, 0, 8);
        g[REG_RIP] = static_cast<greg_t>(pc + i + 3);
        return true;
      }
      // RDRAND (/6) or RDSEED (/7): [66] [REX] 0F C7
      if (!pf3 && !pf2 && (reg_ext == 6u || reg_ext == 7u)) {
        const unsigned width = rex_w ? 8u : (p66 ? 2u : 4u);
        uint64_t rnd = 0;
        const bool ok = fill_random(rnd);
        write_gpr(g, dst, ok ? rnd : 0, width);
        // Clear OF, SF, ZF, AF, PF; set CF = ok.
        uint64_t fl = static_cast<uint64_t>(g[REG_EFL]);
        fl &= ~0x8D5ull;
        if (ok) fl |= 1ull;
        g[REG_EFL] = static_cast<greg_t>(fl);
        g[REG_RIP] = static_cast<greg_t>(pc + i + 3);
        return true;
      }
    }
  }

  // 3. CLFLUSHOPT (66 0F AE /7) and CLWB (66 0F AE /6)
  if (p66 && !pf2 && !pf3 && op2 == 0xAE && i + 3 <= len) {
    const uint8_t modrm = buf[i + 2];
    const unsigned mod = (modrm >> 6) & 3u;
    const unsigned reg_ext = (modrm >> 3) & 7u;
    if (mod != 3u && (reg_ext == 6u || reg_ext == 7u)) {
      Operand op{};
      if (!decode_modrm(buf + i + 2, len - (i + 2), rex, g, op)) return false;
      __asm__ volatile("mfence" ::: "memory");
      g[REG_RIP] = static_cast<greg_t>(pc + i + 2 + op.consumed);
      return true;
    }
  }

  // 4. POPCNT r, r/m: F3 [66] [REX] 0F B8 /r
  if (pf3 && !pf2 && op2 == 0xB8 && i + 3 <= len) {
    const unsigned width = rex_w ? 8u : (p66 ? 2u : 4u);
    const unsigned dst = (((buf[i + 2] >> 3) & 7u) | rex_r);
    Operand op{};
    if (!decode_modrm(buf + i + 2, len - (i + 2), rex, g, op)) return false;
    const size_t insn_len = i + 2 + op.consumed;
    uint64_t src = 0;
    if (op.is_mem) {
      const uint64_t addr = op.rip_rel ? (pc + insn_len + op.addr) : op.addr;
      if (!read_bytes(addr, &src, width)) return false;
    } else {
      src = read_gpr(g, op.reg);
    }
    if (width == 2) src &= 0xFFFFull;
    else if (width == 4) src &= 0xFFFFFFFFull;
    const uint64_t count = static_cast<uint64_t>(__builtin_popcountll(src));
    write_gpr(g, dst, count, width);
    // Clear OF, SF, AF, CF, PF; ZF = (src == 0).
    uint64_t fl = static_cast<uint64_t>(g[REG_EFL]);
    fl &= ~0x8D5ull;
    if (src == 0) fl |= 0x40ull;
    g[REG_EFL] = static_cast<greg_t>(fl);
    g[REG_RIP] = static_cast<greg_t>(pc + insn_len);
    return true;
  }

  // 5. Three-byte 0F 38 opcodes: MOVBE (F0/F1), ADCX (66 F6), ADOX (F3 F6)
  if (op2 == 0x38 && i + 4 <= len) {
    const uint8_t op3 = buf[i + 2];
    const unsigned reg = (((buf[i + 3] >> 3) & 7u) | rex_r);
    Operand op{};
    if (!decode_modrm(buf + i + 3, len - (i + 3), rex, g, op)) return false;
    const size_t insn_len = i + 3 + op.consumed;
    const uint64_t addr = op.rip_rel ? (pc + insn_len + op.addr) : op.addr;

    // MOVBE r, m (F0) / MOVBE m, r (F1)
    if (!pf2 && !pf3 && (op3 == 0xF0 || op3 == 0xF1) && op.is_mem) {
      const unsigned width = rex_w ? 8u : (p66 ? 2u : 4u);
      if (op3 == 0xF0) {
        uint64_t raw = 0;
        if (!read_bytes(addr, &raw, width)) return false;
        write_gpr(g, reg, bswap_width(raw, width), width);
      } else {
        if (!write_bytes) return false;
        const uint64_t swapped = bswap_width(read_gpr(g, reg), width);
        if (!write_bytes(addr, &swapped, width)) return false;
      }
      g[REG_RIP] = static_cast<greg_t>(pc + insn_len);
      return true;
    }

    // ADCX (66 0F 38 F6 /r) & ADOX (F3 0F 38 F6 /r)
    if (!pf2 && op3 == 0xF6 && (p66 ^ pf3)) {
      const unsigned width = rex_w ? 8u : 4u;
      uint64_t rhs = 0;
      if (op.is_mem) {
        if (!read_bytes(addr, &rhs, width)) return false;
      } else {
        rhs = read_gpr(g, op.reg);
      }
      uint64_t lhs = read_gpr(g, reg);
      uint64_t fl = static_cast<uint64_t>(g[REG_EFL]);
      const uint64_t flag_bit = p66 ? 1ull /* CF */ : (1ull << 11) /* OF */;
      const unsigned carry_in = (fl & flag_bit) ? 1u : 0u;
      uint64_t sum = 0;
      bool carry_out = false;
      if (width == 8) {
        const unsigned __int128 total =
            static_cast<unsigned __int128>(lhs) + static_cast<unsigned __int128>(rhs) + carry_in;
        sum = static_cast<uint64_t>(total);
        carry_out = (total >> 64) != 0;
      } else {
        const uint64_t total = (lhs & 0xFFFFFFFFull) + (rhs & 0xFFFFFFFFull) + carry_in;
        sum = total & 0xFFFFFFFFull;
        carry_out = (total >> 32) != 0;
      }
      write_gpr(g, reg, sum, width);
      if (carry_out) fl |= flag_bit;
      else fl &= ~flag_bit;
      g[REG_EFL] = static_cast<greg_t>(fl);
      g[REG_RIP] = static_cast<greg_t>(pc + insn_len);
      return true;
    }
  }

  return false;
}

}  // namespace tuxintosh::isa_x86
#endif
