// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the descriptors that the guest marked close-on-exec.
#pragma once

namespace apfelkern::cloexec {
// An exec here is no host execve: the process loads the new program in place (proc.cpp), so
// the host closes no descriptor. The host flag FD_CLOEXEC alone does not tell what to close:
// the kernel also sets it on its own descriptors below 900 (its epoll, the sockets of the host
// links, the fsevents pipes). So the kernel notes each descriptor that the guest marks, with
// the identity of its file, and closes at an exec those whose mark, file and host flag still
// agree. Without this a child kept the write end of git's "exec worked" pipe, and git waited
// for the end of that pipe until the child ended: a clone over HTTP stopped.

// The guest made `fd` (or changed it): `on` is whether it is now close-on-exec.
void note(int fd, bool on);

// Before the load of a new program: fills `out` with the descriptors to close (at most `cap`)
// and forgets every mark. Returns their number.
int take(int* out, int cap);
}  // namespace apfelkern::cloexec
