// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the time zone of the host, set in the root for the guest.
#pragma once

namespace apfelkern {
// Points private/var/db/timezone/localtime and private/etc/localtime of the root at the
// zone of the host. Nothing changes if the host names no zone or the zone data of the root
// (usr/share/zoneinfo.default) does not have it.
void set_host_time_zone(const char* root);
}  // namespace apfelkern
