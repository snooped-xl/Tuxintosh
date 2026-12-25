// SPDX-License-Identifier: GPL-3.0-or-later

// The first code of ikernel on x86_64: frees the guest's high address range before the C
// library starts.
//
// macOS for x86_64 has its shared region at 0x7FF800000000 and its commpage at
// 0x7FFFFFE00000. Linux puts a new process's stack at the top of the same range (and, on
// some kernels, the vDSO beside it). ikernel on arm64 has no such start: the iOS range
// (4 to 96 GiB) is free there, and vm::reserve_all (iDroid kernel/vm.cpp) only reserves it.
//
// apfelkern_start is the ELF entry point (-Wl,-e,apfelkern_start). It
//   1. maps a new stack below 4 GiB and copies the kernel's start block to it (argc, argv,
//      envp, the auxiliary vector and their strings), with every pointer moved;
//   2. hides the vDSO from the C library if it is in the high range (system calls then);
//   3. switches to the new stack, unmaps the whole high range and reserves it PROT_NONE,
//      so that nothing of the host maps there again;
//   4. jumps to the C library's _start.
// fork keeps all of it: the child has the parent's mappings.
//
// No C library here: nothing of it is set up yet. Build with -fno-stack-protector.
#include <stddef.h>
#include <stdint.h>

#include "start.h"

#define SYS_mmap 9
#define SYS_munmap 11
#define SYS_exit_group 231
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_NORESERVE 0x4000
#define MAP_FIXED_NOREPLACE 0x100000

#define AT_NULL 0
#define AT_IGNORE 1
#define AT_PLATFORM 15
#define AT_BASE_PLATFORM 24
#define AT_RANDOM 25
#define AT_EXECFN 31
#define AT_SYSINFO_EHDR 33

#define PAGE 0x1000ull
#define STACK_TOP 0xE0000000ull      // the new stack ends here: below 4 GiB, above the heap
#define STACK_ROOM (8ull << 20)      // for the main thread, under the start block
#define HOST_TOP 0x7FFFFFFFF000ull   // the end of Linux's user range (47-bit)

static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
  register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
  long ret;
  __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return ret;
}

static __attribute__((noreturn)) void die(int code) {
  for (;;) sys6(SYS_exit_group, code, 0, 0, 0, 0, 0);
}

static uint64_t str_end(uint64_t s) {
  const char* p = (const char*)s;
  while (*p) ++p;
  return (uint64_t)p + 1;
}

// On the old stack. `sp` is the kernel's start block: argc, argv[], 0, envp[], 0, auxv.
// Returns the new stack pointer, where the same block is.
__attribute__((used)) uint64_t apfelkern_move_stack(uint64_t* sp) {
  // Where the block ends: after the last string (or the 16 random bytes) it points to.
  uint64_t hi = (uint64_t)sp;
  uint64_t* p = sp + 1;
  for (; *p; ++p) if (str_end(*p) > hi) hi = str_end(*p);  // argv
  for (++p; *p; ++p) if (str_end(*p) > hi) hi = str_end(*p);  // envp
  uint64_t* auxv = ++p;
  for (; p[0] != AT_NULL; p += 2) {
    if (p[0] == AT_PLATFORM || p[0] == AT_BASE_PLATFORM || p[0] == AT_EXECFN) {
      if (str_end(p[1]) > hi) hi = str_end(p[1]);
    } else if (p[0] == AT_RANDOM) {
      if (p[1] + 16 > hi) hi = p[1] + 16;
    }
  }
  if ((uint64_t)(p + 2) > hi) hi = (uint64_t)(p + 2);
  hi = (hi + PAGE - 1) & ~(PAGE - 1);  // still inside the stack's mapping, which ends on a page
  const uint64_t len = hi - (uint64_t)sp;

  const uint64_t size = ((len + PAGE - 1) & ~(PAGE - 1)) + STACK_ROOM;
  long m = sys6(SYS_mmap, (long)(STACK_TOP - size), (long)size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (m < 0 || (uint64_t)m != STACK_TOP - size) die(125);
  uint64_t* nsp = (uint64_t*)(STACK_TOP - len);  // the same offset in its page: len is page-relative
  const uint64_t delta = (uint64_t)nsp - (uint64_t)sp;
  for (uint64_t i = 0; i < len; ++i) ((volatile uint8_t*)nsp)[i] = ((const uint8_t*)sp)[i];

  uint64_t* q = nsp + 1;
  for (; *q; ++q) *q += delta;
  for (++q; *q; ++q) *q += delta;
  for (++q; q[0] != AT_NULL; q += 2) {
    if (q[0] == AT_PLATFORM || q[0] == AT_BASE_PLATFORM || q[0] == AT_EXECFN || q[0] == AT_RANDOM)
      q[1] += delta;
    else if (q[0] == AT_SYSINFO_EHDR && q[1] >= APFELKERN_HIGH_LO)
      q[0] = AT_IGNORE;  // the vDSO goes with the range: the C library makes system calls
  }
  (void)auxv;
  return (uint64_t)nsp;
}

// On the new stack: the old one, and whatever else the kernel put in the high range, goes.
__attribute__((used)) void apfelkern_free_high(void) {
  sys6(SYS_munmap, (long)APFELKERN_HIGH_LO, (long)(HOST_TOP - APFELKERN_HIGH_LO), 0, 0, 0, 0);
  long m = sys6(SYS_mmap, (long)APFELKERN_HIGH_LO, (long)(HOST_TOP - APFELKERN_HIGH_LO), PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  if (m < 0) die(124);
}

__asm__(
    ".text\n"
    ".globl apfelkern_start\n"
    ".type apfelkern_start, @function\n"
    "apfelkern_start:\n"
    "  xorl %ebp, %ebp\n"
    "  movq %rsp, %rdi\n"
    "  andq $-16, %rsp\n"
    "  call apfelkern_move_stack\n"
    "  movq %rax, %rsp\n"          // the new stack, at the copied start block
    "  movq %rax, %rbx\n"
    "  andq $-16, %rsp\n"
    "  call apfelkern_free_high\n"
    "  movq %rbx, %rsp\n"
    "  xorl %edx, %edx\n"          // no function for atexit
    "  xorl %ebx, %ebx\n"
    "  jmp _start\n"
    ".size apfelkern_start, .-apfelkern_start\n");
