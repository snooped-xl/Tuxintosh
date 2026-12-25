// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Apfelkern: the only mountable image here is an actual read-only FUSE mount
// from fwprep. Host and guest paths are never interchangeable. Keep the state
// per lookup so a detach in another process cannot leave a stale mount cache.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "path.h"

namespace apfelkern::disk {
inline bool enabled = false;
inline constexpr const char* helper = "/usr/libexec/apfelkern-disk";
inline bool handles(const char* exe, int argc, char* const* argv) {
  if (!enabled || argc < 2 || strcmp(exe, "/usr/bin/hdiutil")) return false;
  const char* verb = argv[1];
  return !strcmp(verb, "attach") || !strcmp(verb, "mount") || !strcmp(verb, "info") ||
         !strcmp(verb, "detach") || !strcmp(verb, "unmount") || !strcmp(verb, "eject");
}

constexpr int32_t base = 0x3000000;
constexpr bool image_id(int32_t id) { return (id & 0xff000000u) == base; }
struct Volume {
  char on[266], from[32];
  int32_t fsid;
  bool hfs, hidden;

  bool read_at(int parent, const char* name) {
    if (!name[0] || name[0] == '.' || strlen(name) > 255 || strchr(name, '/')) return false;
    int fd = openat(parent, name, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
    if (fd < 0) return false;
    struct statfs s{};
    char token[32] = {};
    ssize_t n = -1;
    // Linux FUSE_SUPER_MAGIC and ST_RDONLY. A marker in a copied folder
    // must not grant that folder volume status.
    if (!fstatfs(fd, &s) && s.f_type == 0x65735546 && (s.f_flags & 1))
      n = fgetxattr(fd, "user.apfelkern.image-v1", token, sizeof(token)-1);
    close(fd);
    if (n <= 0 || memchr(token, 0, n)) return false;
    hfs = !strncmp(token, "hfs-", 4);
    if (!hfs && strncmp(token, "apfs-", 5)) return false;
    const char* p = token + (hfs ? 4 : 5);
    unsigned id = 0;
    while (*p >= '0' && *p <= '9') {
      id = id * 10 + (*p++ - '0');
      if (id > 0xffffffu) return false;
    }
    hidden = !strcmp(p, "-hidden");
    if (id < 100 || (*p && !hidden)) return false;
    snprintf(on, sizeof on, "/Volumes/%s", name);
    snprintf(from, sizeof from, "/dev/disk%u", id);
    fsid = base + static_cast<int32_t>(id);
    return true;
  }
  static int folder() {
    char host[idroid::path::kMax];
    if (!enabled || idroid::path::resolve("/Volumes", false, host) != 0) return -1;
    return open(host, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
  }
  bool match(const char* guest) {
    if (!enabled || strncmp(guest, "/Volumes/", 9)) return false;
    const size_t len = strcspn(guest + 9, "/");
    if (len == 0 || len > 255) return false;
    char name[256];
    memcpy(name, guest + 9, len);
    name[len] = 0;
    int parent = folder();
    if (parent < 0) return false;
    bool ok = read_at(parent, name);
    close(parent);
    return ok;
  }
};
template<class Visit> inline void enumerate(Visit&& visit) {
  int parent = Volume::folder();
  if (parent < 0) return;
  DIR* dir = fdopendir(parent);
  if (!dir) {close(parent); return;}
  Volume v;
  while (dirent* de = readdir(dir)) {
    if (de->d_type != DT_DIR && de->d_type != DT_UNKNOWN) continue;
    if (v.read_at(parent, de->d_name) && !visit(v)) break;
  }
  closedir(dir);
}

// The host owns the FUSE connection. Ask it to detach this exact volume and
// wait for confirmation, without following any path in the reply. Use a
// bounded wait so a stopped desktop helper cannot hang a system service.
inline bool eject(const Volume& volume, bool force) {
  char box[idroid::path::kMax];
  if (idroid::path::resolve("/Library/Application Support/Apfelkern/DiskImages", false, box)) return false;
  int dir = open(box, O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
  if (dir < 0) return false;
  uint64_t nonce[2];
  if (getrandom(nonce,sizeof nonce,0) != sizeof nonce) {close(dir);return false;}
  char part[48], request[48], reply[48], data[80];
  snprintf(part,sizeof part,"%016llx%016llx.part",(unsigned long long)nonce[0],(unsigned long long)nonce[1]);
  snprintf(request,sizeof request,"%.32s.request",part);
  snprintf(reply,sizeof reply,"%.32s.reply",part);
  int size=snprintf(data,sizeof data,"APF-DETACH\n%s\n%d",volume.from,force);
  int fd=openat(dir,part,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
  if (fd < 0) {close(dir);return false;}
  bool sent=write(fd,data,size)==size;
  close(fd);
  if (!sent || renameat(dir,part,dir,request)) {unlinkat(dir,part,0);close(dir);return false;}
  bool success=false;
  for (int i=0;i<200;++i) {
    fd=openat(dir,reply,O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if (fd>=0) {
      char result[3];
      success=read(fd,result,3)==3 && !memcmp(result,"OK\n",3);
      close(fd);
      unlinkat(dir,reply,0);
      break;
    }
    if (errno!=ENOENT) break;
    usleep(25000);
  }
  unlinkat(dir,request,0);
  close(dir);
  Volume after;
  return success && (!after.match(volume.on) || after.fsid!=volume.fsid);
}
} // namespace apfelkern::disk
