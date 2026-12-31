// SPDX-License-Identifier: GPL-3.0-or-later
// Build with: c++ -std=c++20 -O2 -Ikernel tests/x86_isa_compat.cpp -o /tmp/x86_isa_compat && /tmp/x86_isa_compat
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ucontext.h>

#include "arch/x86_64/isa_compat_x86.h"

namespace {

bool mem_read(uint64_t addr, void* dst, size_t len) {
  memcpy(dst, reinterpret_cast<const void*>(addr), len);
  return true;
}

bool mem_write(uint64_t addr, const void* src, size_t len) {
  memcpy(reinterpret_cast<void*>(addr), src, len);
  return true;
}

ucontext_t make_uc(const uint8_t* code) {
  ucontext_t uc{};
  uc.uc_mcontext.gregs[REG_RIP] = reinterpret_cast<greg_t>(code);
  return uc;
}

}  // namespace

int main() {
  // 1. RDPID %rax (f3 0f c7 f8) and RDPID %r12 (f3 41 0f c7 fc)
  {
    const uint8_t code[] = {0xF3, 0x0F, 0xC7, 0xF8};
    auto uc = make_uc(code);
    uc.uc_mcontext.gregs[REG_RAX] = 0x123456789ABCDEF0ull;
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RAX] == 0);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(code + 4));

    const uint8_t code2[] = {0xF3, 0x41, 0x0F, 0xC7, 0xFC};
    uc = make_uc(code2);
    uc.uc_mcontext.gregs[REG_R12] = 99;
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_R12] == 0);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(code2 + 5));
  }

  // 2. RDTSCP (0f 01 f9)
  {
    const uint8_t code[] = {0x0F, 0x01, 0xF9};
    auto uc = make_uc(code);
    uc.uc_mcontext.gregs[REG_RCX] = 0xDEAD;
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RCX] == 0);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(code + 3));
  }

  // 3. RDRAND %edx (0f c7 f2) & RDSEED %r9 (49 0f c7 f9)
  {
    const uint8_t code[] = {0x0F, 0xC7, 0xF2};
    auto uc = make_uc(code);
    uc.uc_mcontext.gregs[REG_RDX] = 0xFFFFFFFF00000000ull;
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert((static_cast<uint64_t>(uc.uc_mcontext.gregs[REG_RDX]) >> 32) == 0);
    assert((uc.uc_mcontext.gregs[REG_EFL] & 1) == 1);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(code + 3));

    const uint8_t code2[] = {0x49, 0x0F, 0xC7, 0xF9};
    uc = make_uc(code2);
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert((uc.uc_mcontext.gregs[REG_EFL] & 1) == 1);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(code2 + 4));
  }

  // 4. MOVBE load (48 0f 38 f0 07 -> movbe (%rdi), %rax) and store (0f 38 f1 07 -> movbe %eax, (%rdi))
  {
    uint64_t mem = 0x0102030405060708ull;
    const uint8_t load64[] = {0x48, 0x0F, 0x38, 0xF0, 0x07};
    auto uc = make_uc(load64);
    uc.uc_mcontext.gregs[REG_RDI] = reinterpret_cast<greg_t>(&mem);
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(static_cast<uint64_t>(uc.uc_mcontext.gregs[REG_RAX]) == 0x0807060504030201ull);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(load64 + 5));

    uint32_t mem32 = 0;
    const uint8_t store32[] = {0x0F, 0x38, 0xF1, 0x07};
    uc = make_uc(store32);
    uc.uc_mcontext.gregs[REG_RAX] = 0x11223344u;
    uc.uc_mcontext.gregs[REG_RDI] = reinterpret_cast<greg_t>(&mem32);
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(mem32 == 0x44332211u);
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(store32 + 4));
  }

  // 5. POPCNT %rdi, %rax (f3 48 0f b8 c7) & zero flag check
  {
    const uint8_t code[] = {0xF3, 0x48, 0x0F, 0xB8, 0xC7};
    auto uc = make_uc(code);
    uc.uc_mcontext.gregs[REG_RDI] = 0xF00F000000000001ull;  // 9 bits set
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RAX] == 9);
    assert((uc.uc_mcontext.gregs[REG_EFL] & 0x40) == 0);

    uc = make_uc(code);
    uc.uc_mcontext.gregs[REG_RDI] = 0;
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RAX] == 0);
    assert((uc.uc_mcontext.gregs[REG_EFL] & 0x40) == 0x40);
  }

  // 6. ADCX %rbx, %rax (66 48 0f 38 f6 c3) preserves OF while updating CF;
  //    ADOX %rbx, %rax (f3 48 0f 38 f6 c3) preserves CF while updating OF.
  {
    const uint8_t adcx[] = {0x66, 0x48, 0x0F, 0x38, 0xF6, 0xC3};
    auto uc = make_uc(adcx);
    uc.uc_mcontext.gregs[REG_RAX] = static_cast<greg_t>(0xFFFFFFFFFFFFFFFFull);
    uc.uc_mcontext.gregs[REG_RBX] = 1;
    uc.uc_mcontext.gregs[REG_EFL] = (1ull << 11);  // OF=1, CF=0
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RAX] == 0);
    assert((uc.uc_mcontext.gregs[REG_EFL] & 1) == 1);          // CF=1
    assert((uc.uc_mcontext.gregs[REG_EFL] & (1 << 11)) != 0);  // OF preserved

    const uint8_t adox[] = {0xF3, 0x48, 0x0F, 0x38, 0xF6, 0xC3};
    uc = make_uc(adox);
    uc.uc_mcontext.gregs[REG_RAX] = 5;
    uc.uc_mcontext.gregs[REG_RBX] = 7;
    uc.uc_mcontext.gregs[REG_EFL] = 1 | (1ull << 11);  // CF=1, OF=1
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RAX] == 13);       // 5 + 7 + OF(1)
    assert((uc.uc_mcontext.gregs[REG_EFL] & 1) == 1);  // CF preserved
    assert((uc.uc_mcontext.gregs[REG_EFL] & (1 << 11)) == 0);  // OF cleared
  }

  // 7. CLFLUSHOPT (%rdi) (66 0f ae 3f) & unknown UD2 (0f 0b) rejected
  {
    const uint8_t clflushopt[] = {0x66, 0x0F, 0xAE, 0x3F};
    auto uc = make_uc(clflushopt);
    assert(tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
    assert(uc.uc_mcontext.gregs[REG_RIP] == reinterpret_cast<greg_t>(clflushopt + 4));

    const uint8_t ud2[] = {0x0F, 0x0B};
    uc = make_uc(ud2);
    assert(!tuxintosh::isa_x86::emulate(&uc, mem_read, mem_write));
  }

  puts("PASS x86_64 SIGILL ISA compatibility emulation");
  return 0;
}
