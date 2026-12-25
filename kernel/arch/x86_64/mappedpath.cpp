// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the path of a file that this process has in its memory or behind a descriptor.
#include "mappedpath.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace apfelkern {
namespace {

// A line of /proc/self/maps: range, access, offset, device, inode, path.
bool maps_path(uint64_t ino, char* host_out, size_t cap) {
  FILE* f = fopen("/proc/self/maps", "re");
  if (!f) return false;
  char line[4608];
  bool found = false;
  while (!found && fgets(line, sizeof line, f)) {
    unsigned long long inode = 0;
    int at = 0;
    if (sscanf(line, "%*s %*s %*s %*s %llu %n", &inode, &at) < 1 || inode != ino || !at) continue;
    const char* p = line + at;
    if (*p != '/') continue;
    size_t len = strcspn(p, "\n");
    if (len >= cap) continue;
    memcpy(host_out, p, len);
    host_out[len] = '\0';
    found = true;
  }
  fclose(f);
  return found;
}

bool descriptor_path(uint64_t ino, char* host_out, size_t cap) {
  DIR* d = opendir("/proc/self/fd");
  if (!d) return false;
  bool found = false;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    const int fd = atoi(e->d_name);
    struct stat st;
    if (fd == dirfd(d) || fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_ino) != ino) continue;
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t n = readlink(link, host_out, cap - 1);
    if (n <= 0 || host_out[0] != '/') continue;
    host_out[n] = '\0';
    found = true;
    break;
  }
  closedir(d);
  return found;
}

}  // namespace

bool mapped_host_path(uint64_t ino, char* host_out, size_t cap) {
  if (!ino || cap < 2) return false;
  return maps_path(ino, host_out, cap) || descriptor_path(ino, host_out, cap);
}

}  // namespace apfelkern
