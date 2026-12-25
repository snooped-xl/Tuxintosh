// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Apfelkern: one demand-paged, size-aligned host block per thread. Assembly
// switches to the same block that C++ registers with Linux for signal delivery.
// Keep the constant assembler-compatible and a power of two.
#define APFELKERN_X86_HOST_STACK_SIZE 0x100000
