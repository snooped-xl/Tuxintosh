// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: gives the guest the time zone of the host.
//
// macOS reads its zone from two links. /var/db/timezone/localtime is the one that System
// Settings writes, and fwprep makes it with UTC. /etc/localtime is a link of its own in the
// data template of macOS, to US/Pacific, and the menu bar clock and date(1) read it. Both
// get the zone of the host at each start of the kernel, so a zone that the host changed
// while the guest was off holds at the next boot.
//
// The idea is that of iDroid's app (GuestFiles.timeZone, iDroid b7cf994), which does the
// same with the zone of Android. This is new code.
#include "hosttime.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace apfelkern {
namespace {

// A zone name as the zone data has it: parts of letters, digits, '_', '+' and '-', with
// '/' between them. Anything else (an absolute path, "..", a POSIX rule) is not a name.
bool is_zone_name(const char* zone) {
  if (!*zone || strlen(zone) > 100) return false;
  bool part_start = true;
  for (const char* p = zone; *p; ++p) {
    const char ch = *p;
    const bool word = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' ||
                      ch == '+' || ch == '-';
    if (word) part_start = false;
    else if (ch == '/' && !part_start) part_start = true;
    else return false;
  }
  return !part_start;
}

// The zone of the host: TZ if it names a zone, else the target of /etc/localtime, which
// systemd keeps as a link into the zone data (".../zoneinfo/Europe/Berlin").
bool host_zone(char* zone, size_t size) {
  if (const char* tz = getenv("TZ")) {
    if (*tz == ':') ++tz;
    if (is_zone_name(tz) && strlen(tz) < size) {
      strcpy(zone, tz);
      return true;
    }
  }
  char target[512];
  const ssize_t n = readlink("/etc/localtime", target, sizeof target - 1);
  if (n <= 0) return false;
  target[n] = 0;
  static const char kData[] = "zoneinfo/";
  const char* name = strstr(target, kData);
  if (!name) return false;
  name += sizeof kData - 1;
  if (!is_zone_name(name) || strlen(name) >= size) return false;
  strcpy(zone, name);
  return true;
}

// Makes `link` point at `target`: a new link beside it, then a rename, so that a reader
// never finds the link missing.
void set_link(const char* link, const char* target) {
  char now[512], fresh[4096 + 8];
  const ssize_t n = readlink(link, now, sizeof now - 1);
  if (n > 0) {
    now[n] = 0;
    if (!strcmp(now, target)) return;
  }
  snprintf(fresh, sizeof fresh, "%s.new", link);
  unlink(fresh);
  if (symlink(target, fresh) != 0 || rename(fresh, link) != 0) unlink(fresh);
}

}  // namespace

void set_host_time_zone(const char* root) {
  char zone[128], file[4096], target[256];
  if (!host_zone(zone, sizeof zone)) return;
  snprintf(file, sizeof file, "%s/usr/share/zoneinfo.default/%s", root, zone);
  struct stat st;
  if (stat(file, &st) != 0 || !S_ISREG(st.st_mode)) return;  // the firmware has no such zone
  snprintf(target, sizeof target, "/var/db/timezone/zoneinfo/%s", zone);
  snprintf(file, sizeof file, "%s/private/var/db/timezone/localtime", root);
  set_link(file, target);
  snprintf(file, sizeof file, "%s/private/etc/localtime", root);
  set_link(file, target);
}

}  // namespace apfelkern
