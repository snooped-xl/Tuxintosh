// SPDX-License-Identifier: GPL-3.0-or-later
// Build with the macOS SDK and run in the guest. Exercises the actual MIG ABI.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); return 1; } } while (0)

int main(void) {
    mach_vm_size_t count = 0;
    char source[] = "unaligned data";
    char dest[32] = {0};
    mach_port_t task = mach_task_self();
    CHECK(mach_vm_read_overwrite(task, (uintptr_t)source + 1, 7,
                                 (uintptr_t)dest + 1, &count) == KERN_SUCCESS);
    CHECK(count == 7 && dest[0] == 0 && dest[8] == 0 && !memcmp(dest + 1, source + 1, 7));
    CHECK(mach_vm_read_overwrite(task, (uintptr_t)dest + 1, 7,
                                 (uintptr_t)dest + 2, &count) == KERN_SUCCESS);
    CHECK(count == 7 && !memcmp(dest + 2, source + 1, 7));
    CHECK(mach_vm_read_overwrite(task, 0, 0, 0, &count) == KERN_SUCCESS && !count);
    CHECK(mach_vm_read_overwrite(task, UINT64_MAX - 1, 8, (uintptr_t)dest, &count)
          == KERN_INVALID_ADDRESS);
    CHECK(mach_vm_read_overwrite(task, (uintptr_t)source, 8, UINT64_MAX - 1, &count)
          == KERN_INVALID_ADDRESS);
    puts("PASS mach_vm_read_overwrite");
    return 0;
}
