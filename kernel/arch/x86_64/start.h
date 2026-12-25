// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's high address range on x86_64, which start.c frees and reserves before the C
// library starts: from macOS's shared region to the end of the user address space. The
// shared region's base is SHARED_REGION_BASE_X86_64 of XNU's osfmk/mach/shared_region.h.
#pragma once

#define APFELKERN_HIGH_LO 0x00007FF800000000ull
