// SPDX-License-Identifier: GPL-3.0-or-later

// P0 probe for x86_64: what a Linux host lets a native-execution XNU personality do.
// The idea and the name come from iDroid's spikes/p0probe.c (arm64). This file is new code.
//
// Build: scripts/build-kernel.sh (static, with the NDK, linked with kernel/arch/x86_64/start.c,
// which frees the guest's high range before the C library starts).
// Run:   build/kernel/p0probe
//
// Addresses and numbers of the Darwin x86_64 ABI used here (interface facts from XNU's
// public headers: osfmk/mach/shared_region.h, osfmk/i386/cpu_capabilities.h,
// osfmk/mach/i386/syscall_sw.h):
//   shared region   0x00007FF800000000, size 0x00000007FE000000
//   commpage        0x00007FFFFFE00000
//   syscall number  rax = class << 24 | number   (1 Mach, 2 BSD, 3 machine dependent)
//   error           carry flag set, rax = errno
#define _GNU_SOURCE
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef ARCH_SET_GS
#define ARCH_SET_GS 0x1001
#endif
#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_OFF 0
#endif

#define SHARED_BASE 0x00007FF800000000ull
#define SHARED_SIZE 0x00000007FE000000ull
#define COMMPAGE 0x00007FFFFFE00000ull
#define GUEST_LO 0x0000000100000000ull  // where a Mach-O main executable starts
#define GUEST_LOW_END 0x0000700000000000ull  // end of the low guest range
#define GUEST_TEST 0x0000000100000000ull

static int failures;
static void result(const char *name, int ok, const char *detail) {
  printf("%-34s %s  %s\n", name, ok ? "ok  " : "FAIL", detail ? detail : "");
  if (!ok) failures++;
}

// Counts the host mappings inside the guest's high range. The one reservation that start.c
// leaves there (no access) is not the host's: it is the guest's range.
static int high_range_collisions(int print) {
  FILE *f = fopen("/proc/self/maps", "r");
  char line[512];
  int n = 0;
  if (!f) return -1;
  while (fgets(line, sizeof line, f)) {
    unsigned long long lo, hi;
    char perms[8] = "";
    if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
    if (hi <= SHARED_BASE || lo >= 0x0000800000000000ull) continue;
    if (strcmp(perms, "---p") == 0) continue;  // the reservation (in pieces once the probe maps in it)
    if (lo == COMMPAGE) continue;              // the probe's own commpage
    n++;
    if (print) printf("    in the guest's high range: %s", line);
  }
  fclose(f);
  return n;
}

static int in_high(const void *p) { return (uint64_t)p >= SHARED_BASE; }

static _Thread_local volatile sig_atomic_t trapped;
static _Thread_local volatile long long trap_nr, trap_rax, trap_rdi;
static long (*guest_call)(void);

// Runs the guest's system call on this thread: 1 if it trapped and returned the answer.
static int guest_traps(void) {
  trapped = 0;
  long ret = guest_call();
  return trapped && trap_nr == 0x2000004 && trap_rdi == 7 && ret == 42;
}

static void *thread_main(void *arg) {
  int local;
  int *ok = arg;
  *ok = guest_traps() && !in_high(&local);
  return NULL;
}
static void on_sigsys(int sig, siginfo_t *si, void *ucv) {
  ucontext_t *uc = ucv;
  greg_t *g = uc->uc_mcontext.gregs;
  trapped = 1;
  trap_nr = si->si_syscall;
  trap_rax = g[REG_RAX];
  trap_rdi = g[REG_RDI];
  g[REG_RAX] = 42;          // the result XNU would return
  g[REG_EFL] &= ~1ll;       // carry clear: no error
}

int main(void) {
  char d[256];
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("Apfelkern P0 probe (x86_64)\n");

  // 1. CPU: the x86_64h slice of the shared cache needs Haswell features.
  __builtin_cpu_init();
  int avx2 = __builtin_cpu_supports("avx2"), bmi2 = __builtin_cpu_supports("bmi2"),
      fma = __builtin_cpu_supports("fma");
  snprintf(d, sizeof d, "avx2=%d bmi2=%d fma=%d", avx2, bmi2, fma);
  result("cpu runs the x86_64h slice", avx2 && bmi2 && fma, d);

  // 2. Thread pointer: Darwin x86_64 code reads thread data through %gs.
  static uint64_t tsd[4] = {0x1122334455667788ull};
  long r = syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)tsd);
  uint64_t v = 0;
  if (r == 0) __asm__ volatile("movq %%gs:0, %0" : "=r"(v));
  result("gs base by arch_prctl", r == 0 && v == tsd[0], "");
  result("gs base by wrgsbase (FSGSBASE)", (getauxval(AT_HWCAP2) & 2) != 0,
         "optional: faster thread switch");

  // 3. Address space: the guest's fixed high addresses are free of the host (start.c).
  int local;
  snprintf(d, sizeof d, "stack at %p", (void *)&local);
  result("host stack below the high range", !in_high(&local), d);
  int col = high_range_collisions(1);
  snprintf(d, sizeof d, "%d host mapping(s) there", col);
  result("high range free of host mappings", col == 0, d);
  unsigned long vdso = getauxval(AT_SYSINFO_EHDR);
  snprintf(d, sizeof d, vdso ? "at %#lx" : "hidden: it was in the high range", vdso);
  result("vdso outside the high range", !in_high((void *)vdso), d);
  struct timespec ts = {0};
  result("clock_gettime still works", clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec > 0, "");
  void *p = mmap((void *)SHARED_BASE, SHARED_SIZE, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  result("map the whole shared region", p == (void *)SHARED_BASE,
         p == MAP_FAILED ? strerror(errno) : "");
  p = mmap((void *)COMMPAGE, 0x2000, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (p == (void *)COMMPAGE) *(volatile uint64_t *)COMMPAGE = 1;
  result("map and write the commpage", p == (void *)COMMPAGE && *(volatile uint64_t *)COMMPAGE == 1,
         p == MAP_FAILED ? strerror(errno) : "");

  // 4. Syscall User Dispatch (Linux 5.11): the alternative to seccomp.
  r = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, 0);
  result("syscall user dispatch present", r == 0, r ? strerror(errno) : "");

  // 5. Trap: a Darwin `syscall` in guest code comes back as SIGSYS, with its registers.
  uint8_t *code = mmap((void *)GUEST_TEST, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (code != (void *)GUEST_TEST) {
    result("map guest code at 4 GiB", 0, strerror(errno));
    return 1;
  }
  // mov eax, 0x2000004 (BSD write); mov edi, 7; syscall; ret
  static const uint8_t stub[] = {0xb8, 0x04, 0x00, 0x00, 0x02, 0xbf, 0x07, 0x00,
                                 0x00, 0x00, 0x0f, 0x05, 0xc3};
  memcpy(code, stub, sizeof stub);
  struct sigaction sa = {0};
  sa.sa_sigaction = on_sigsys;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSYS, &sa, NULL);
  // Trap every system call whose instruction pointer is in the guest's ranges: from 4 GiB
  // up to kGuestLowEnd (programs, heaps), and from the shared region up (cache, commpage).
  // The host's own code must stay outside both: below 4 GiB for a static ikernel. A host
  // that is linked dynamically has its libraries between the two ranges on most runs.
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(GUEST_LO >> 32), 0, 3),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(GUEST_LOW_END >> 32), 0, 1),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(SHARED_BASE >> 32), 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
      syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog)) {
    result("install the seccomp filter", 0, strerror(errno));
    return 1;
  }
  guest_call = (long (*)(void))code;
  int ok = guest_traps();
  snprintf(d, sizeof d, "si_syscall=%#llx rax=%#llx rdi=%lld", trap_nr, trap_rax, trap_rdi);
  result("guest syscall trapped and answered", ok, d);
  result("host syscall still passes", write(1, "", 0) == 0, "");

  // 6. A second thread: its stack is outside the high range and its calls trap too.
  pthread_t t;
  int thread_ok = 0;
  if (pthread_create(&t, NULL, thread_main, &thread_ok) == 0) pthread_join(t, NULL);
  result("thread: stack outside, calls trap", thread_ok, "");

  // 7. fork: the child keeps the moved stack, the filter and the gs base.
  pid_t pid = fork();
  if (pid == 0) {
    uint64_t g = 0;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(g));
    int c = 0;
    if (g != tsd[0]) c |= 1;
    if (!guest_traps()) c |= 2;
    if (in_high(&c) || high_range_collisions(0) != 0) c |= 4;
    _exit(c);
  }
  int status = -1;
  waitpid(pid, &status, 0);
  snprintf(d, sizeof d, "child status %#x (1 gs, 2 trap, 4 high range)", status);
  result("fork keeps stack, filter, gs", pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0, d);

  printf("%s\n", failures ? "some probes failed" : "all probes passed");
  return failures ? 1 : 0;
}
