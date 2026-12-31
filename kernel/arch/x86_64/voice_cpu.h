// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#if defined(__x86_64__) && defined(__linux__)
#include <asm/prctl.h>
#include <atomic>
#include <cerrno>
#include <cpuid.h>
#include <cstdint>
#include <cstring>
#include <signal.h>
#include <string_view>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

// Intel MKL 2021.1 in Discord's macOS noise processor exits the whole renderer
// on AMD before even a 480-sample dot product. Give that image an Intel vendor
// for x86 dispatch only. No extra ISA bits, code edits or changes to sysctl.
namespace tuxintosh::voice_cpu {
inline constinit std::atomic<bool> active{false};
inline constinit std::atomic<uint64_t> image{0};
static_assert(std::atomic<uint64_t>::is_always_lock_free);
inline bool enable_native(bool native) {
  return syscall(SYS_arch_prctl, ARCH_SET_CPUID, native ? 1UL : 0UL) == 0;
}
inline void exec(std::string_view path) {
  // Guest exec replaces the image without a host execve. Reset inherited
  // CPUID policy as well as the old module address before starting dyld.
  image.store(0,std::memory_order_relaxed);
  if (active.load(std::memory_order_relaxed)) {
    if (!enable_native(true)) return;
    active.store(false,std::memory_order_relaxed);
  }
  if (!path.ends_with("/Discord Helper (Renderer).app/Contents/MacOS/Discord Helper (Renderer)") ||
      path.find("/Discord.app/Contents/Frameworks/")==std::string_view::npos) return;
  unsigned a,b,c,d;
  __cpuid(0,a,b,c,d);
  if (b!=0x68747541 || d!=0x69746e65 || c!=0x444d4163) return; // AuthenticAMD
  __cpuid_count(1,0,a,b,c,d);
  if ((c & 0x18080000u)!=0x18080000u) return; // SSE4.1, OSXSAVE, AVX
  unsigned xlo, xhi;
  __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
  if ((xlo & 6) != 6) return;  // XMM and YMM state are both enabled
  __cpuid_count(7,0,a,b,c,d);
  if (!(b & (1u<<5))) return; // AVX2
  if (enable_native(false)) active.store(true,std::memory_order_relaxed);
}
inline bool matches(uint64_t encoded,uint64_t pc) {
  return encoded && (pc>>12)-(encoded>>24)<(encoded&0xffffffu);
}
inline void invalidate(uint64_t base,uint64_t length) {
  uint64_t old=image.load(std::memory_order_relaxed);
  if (!old) return;
  uint64_t start=(old>>24)<<12;
  if (base < start+((old&0xffffffu)<<12) && start<base+length)
    image.compare_exchange_strong(old,0,std::memory_order_relaxed);
}
inline void mapped(uint64_t base,uint64_t length,std::string_view file) {
  // Store page and page count together to keep signal reads lock free.
  if (!file.ends_with("/discord_krisp/discord_krisp.node") || !length ||
      (base|length)&4095 || (base>>52) || (length>>12)>0xffffffu) return;
  image.store(((base>>12)<<24)|(length>>12),std::memory_order_relaxed);
}
inline bool dispatch(ucontext_t* uc,bool (*read_bytes)(uint64_t,void*,size_t)) {
  auto& g=uc->uc_mcontext.gregs;
  const auto pc=static_cast<uint64_t>(g[REG_RIP]);
  if (!active.load(std::memory_order_relaxed) || g[REG_TRAPNO]!=13) return false;
  uint16_t opcode=0;
  if (!read_bytes(pc,&opcode,sizeof(opcode)) || opcode!=0xa20f) return false;
  // Linux CPUID faulting is per thread. Always forward native values for
  // other libraries, including the renderer, runtime and kernel itself.
  if (!enable_native(true)) return false;
  unsigned a,b,c,d;
  unsigned leaf=static_cast<unsigned>(g[REG_RAX]);
  __cpuid_count(leaf,static_cast<unsigned>(g[REG_RCX]),a,b,c,d);
  enable_native(false);
  if (matches(image.load(std::memory_order_relaxed),pc)) {
    if (leaf==0) {
      b=0x756e6547; d=0x49656e69; c=0x6c65746e; // GenuineIntel
    } else if (leaf==7 && static_cast<unsigned>(g[REG_RCX])==0) {
      // Match the Darwin commpage: this kernel does not expose AVX-512.
      b &= ~0xdc230000u;  // F, DQ, IFMA, PF, ER, CD, BW, VL
      c &= ~0x00005842u;  // VBMI, VBMI2, VNNI, BITALG, VPOPCNTDQ
      d &= ~0x0080010cu;  // 4VNNIW, 4FMAPS, VP2INTERSECT, FP16
    } else if (leaf==7 && static_cast<unsigned>(g[REG_RCX])==1) {
      a &= ~(1u<<5); // AVX512 BF16
    }
  }
  g[REG_RAX]=a;g[REG_RBX]=b;g[REG_RCX]=c;g[REG_RDX]=d;g[REG_RIP]+=2;
  return true;
}
} // namespace tuxintosh::voice_cpu
#endif
