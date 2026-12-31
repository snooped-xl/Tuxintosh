// SPDX-License-Identifier: GPL-3.0-or-later
// clang -arch x86_64 -Wl,-pie,-pagezero_size,1000000 intel_low_pie.c -o low-pie
// The size is hexadecimal (16 MiB). Test both the main executable and dyld rebasing.
// Run the same source with the default 4 GiB guard as a control.
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>

static const char message[] = "low PIE";
static const char *volatile rebased = message;
static volatile unsigned char bss[16385];
static int initialized;

__attribute__((constructor)) static void initialize(void) {
    initialized = rebased == message && !bss[0] && !bss[sizeof bss - 1];
    bss[sizeof bss - 1] = 42;
}

int main(void) {
    const struct mach_header *head = _dyld_get_image_header(0);
    if (!head || head->magic != MH_MAGIC_64 || !(head->flags & MH_PIE)) return 1;
    if ((uintptr_t)head < UINT64_C(0x100000000)) return 2;
    if (!initialized || bss[sizeof bss - 1] != 42 || rebased != message) return 3;
    printf("PASS %s, slide %#llx\n", rebased, (unsigned long long)_dyld_get_image_vmaddr_slide(0));
    return 0;
}
