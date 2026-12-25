// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the network of the host, written to a file of the root for the guest.
#pragma once

namespace apfelkern {
// Writes /Library/Application Support/Apfelkern/host-network of the root: the IPv4 address, the mask and the
// router of the host's default route, and the DNS servers of the host. Nothing is written
// if the host has no IPv4 route or the root has no such folder.
void write_host_network(const char* root);
}  // namespace apfelkern
