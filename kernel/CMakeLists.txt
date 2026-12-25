# SPDX-License-Identifier: GPL-3.0-or-later

# The kernel side of Apfelkern: static x86_64 programs built with the Android NDK, as iDroid
# builds ikernel (static, bionic, libc++). A static bionic program needs only the Linux
# kernel, so it runs on a desktop Linux as it is. Configure with scripts/build-kernel.sh.
cmake_minimum_required(VERSION 3.22)
project(apfelkern_kernel LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-stack-protector
                    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

# The entry point that frees the guest's high address range before the C library starts.
# Every program that maps guest memory links it.
add_library(start OBJECT arch/x86_64/start.c)
target_include_directories(start PUBLIC arch/x86_64)
set(APFELKERN_LINK -static -Wl,-e,apfelkern_start)

# The host capability probe (PLAN.md, phase 0).
add_executable(p0probe ../spikes/p0probe.c $<TARGET_OBJECTS:start>)
target_include_directories(p0probe PRIVATE arch/x86_64)
target_link_options(p0probe PRIVATE ${APFELKERN_LINK})

# ikernel for x86_64: the sources of iDroid's kernel/ with the processor code of
# arch/x86_64. Not built: trap.cpp, commpage.cpp (replaced by the files of the same name in
# arch/x86_64, and kept as the reference for merges) and isa_compat.cpp (arm64 only).
add_executable(ikernel
  main.cpp log.cpp darwin.cpp vm.cpp loader.cpp path.cpp identity.cpp signals.cpp
  bsd.cpp bsd_lock.cpp bsd_fd.cpp bsd_sysctl.cpp bsd_proc.cpp bsd_fs.cpp bsd_net.cpp
  bsd_if.cpp bsd_misc.cpp bsd_aio.cpp codesign.cpp mach.cpp mig.cpp ipc.cpp iosurface.cpp gpu.cpp
  shm.cpp proc.cpp memobj.cpp iokit.cpp battery.cpp torch.cpp hostlink.cpp threads.cpp
  kevent.cpp
  arch/x86_64/trap.cpp arch/x86_64/commpage.cpp arch/x86_64/entry.S arch/x86_64/hostnet.cpp
  arch/x86_64/fsevents.cpp arch/x86_64/hosttime.cpp arch/x86_64/rootless.cpp arch/x86_64/script.cpp arch/x86_64/mappedpath.cpp arch/x86_64/sidt.cpp arch/x86_64/cloexec.cpp
  $<TARGET_OBJECTS:start>
)
target_include_directories(ikernel PRIVATE . arch/x86_64)
target_compile_options(ikernel PRIVATE -fno-exceptions -fno-rtti)
target_link_options(ikernel PRIVATE ${APFELKERN_LINK})
