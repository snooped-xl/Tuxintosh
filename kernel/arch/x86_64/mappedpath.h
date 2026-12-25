// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the path of a file that this process has in its memory or behind a descriptor.
#pragma once

#include <cstddef>
#include <cstdint>

namespace apfelkern {
// Finds the file with the host inode number `ino` among the mapped files and the open
// descriptors of this process. Writes its host path to `host_out` (room for `cap` bytes).
// fsgetpath uses it for a file that no other table knows: dyld asks for the path of the
// shared cache of the iOS simulator, which dyld_sim opened and mapped.
bool mapped_host_path(uint64_t ino, char* host_out, size_t cap);
}  // namespace apfelkern
