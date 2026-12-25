// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the storage class of a protected folder.
#pragma once

#include <cstdint>

namespace apfelkern {
// Answers the question of rootless_check_trusted_class and rootless_check_trusted_fd of
// libsystem_sandbox: has this file the storage class `storage_class`? `type` and `target`
// are the filter of the sandbox check: type 1 with a guest path, type 0xf0 with a file
// descriptor. The answer is false for any other type and for a file with no class.
bool has_storage_class(uint64_t type, uint64_t target, const char* storage_class);
}  // namespace apfelkern
