// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: the file system events of the guest (/dev/fsevents).
#pragma once
#include <cstdint>

namespace tuxintosh::fsevents {
// FSEVENTS_CLONE: makes an event stream and gives the descriptor that the guest reads.
// -1: none left. The first stream starts the thread that watches the root.
int clone_stream();
// An ioctl on a descriptor. False: the descriptor is no event stream. `result` is 0 or a
// Linux errno. `arg` is the guest's third argument (a guest address or 0).
bool stream_ioctl(int fd, uint32_t request, uint64_t arg, int* result);
// The guest closed `fd`: release the stream's internal pipe and slot.
void fd_closed(int fd);
}  // namespace tuxintosh::fsevents
