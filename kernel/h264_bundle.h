// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::trap {
bool matches_digest(const uint8_t* data, size_t len, const char* expected);
}

namespace tuxintosh::h264 {
// Do not follow links, even for parent directories. Only advertise the
// driver already provisioned by fwprep. Never install files from the kernel.
inline int leaf(int root, const char* path) {
  int parent = root;
  const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
  while (const char* slash = std::strchr(path, '/')) {
    size_t len = static_cast<size_t>(slash - path);
    char component[64];
    if (!len || len >= sizeof component) {
      if (parent != root) ::close(parent);
      return -1;
    }
    std::memcpy(component, path, len);
    component[len] = 0;
    int next = openat(parent, component, flags | O_DIRECTORY);
    if (parent != root) ::close(parent);
    if (next < 0) return -1;
    parent = next;
    path = slash + 1;
  }
  int fd = openat(parent, path, flags);
  if (parent != root) ::close(parent);
  return fd;
}


struct File {
  const char* path;
  size_t size;
  const char* digest;
  mode_t mode;
};

// Keep these pins in sync with tools/fwprep/metal.go. The driver advertises
// hardware even when the AppleGVA preference is missing. Fail closed for
// unknown installations, without changing the software codec path.
inline constexpr File files[] = {
    {"System/Library/Extensions/reims-graphics.bundle/Contents/Info.plist", 886,
     "573c1f2fca18f70c3311818493247c3a6843cee92554a6ceffce042e476c1a97", 0644},
    {"System/Library/Extensions/reims-graphics.bundle/Contents/MacOS/reims-graphics", 2359520,
     "1363fa76add88aeb9d53a2077e5bc05f2d4f57e891a3a823cfe5e2bc48e012d4", 0755},
    {"System/Library/Extensions/reims-graphics.bundle/Contents/Resources/wire-version-3", 0,
     "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 0644},
    {"System/Library/Extensions/reims-graphics.bundle/Contents/_CodeSignature/CodeResources", 2450,
     "5ec156bcaf7d5403abce540629b2539770bbba787d9e58a5ec415599bcf0b45c", 0644},
    {"Library/Preferences/com.apple.AppleGVA.plist", 223,
     "a832db358119e317a1e746e93f2dffa4b50c1b63163dd59e47ba24c633b49b53", 0644},
};

inline bool matches(int fd, const File& file) {
  struct stat before{}, after{};
  if (fd < 0 || fstat(fd, &before) || !S_ISREG(before.st_mode) || before.st_nlink != 1 ||
      (before.st_mode & 07777) != file.mode || before.st_size != static_cast<off_t>(file.size) ||
      (before.st_uid != 0 && before.st_uid != geteuid())) return false;
  auto* data = static_cast<uint8_t*>(malloc(file.size ? file.size : 1));
  if (!data) return false;
  const bool ok = pread(fd, data, file.size, 0) == static_cast<ssize_t>(file.size) &&
                  idroid::trap::matches_digest(data, file.size, file.digest);
  free(data);
  return ok && !fstat(fd, &after) && before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
         before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

inline bool prepared(const char* root) {
  if (!root || !*root) return false;
  int dir = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir < 0) return false;
  // The launcher may provide verified copies under /Library/GPUBundles for
  // AppleGVA. Accept those only when byte-identical to the pinned system
  // extension; leave a custom vendor bundle alone.
  bool ok = true;
  int vendor = leaf(dir, "Library/GPUBundles");
  if (vendor >= 0) {
    int bundle = leaf(vendor, "reims-graphics.bundle");
    if (bundle >= 0) {
      for (size_t i = 0; i < 4 && ok; ++i) {
        const File& f = files[i];
        const char* rel = std::strstr(f.path, "reims-graphics.bundle/");
        if (!rel) { ok = false; break; }
        rel += std::strlen("reims-graphics.bundle/");
        int fd = leaf(bundle, rel);
        ok = matches(fd, f);
        if (fd >= 0) ::close(fd);
      }
      ::close(bundle);
    } else if (errno != ENOENT) {
      ok = false;
    }
    int hevc = leaf(vendor, "AppleIntelSKLGraphicsVADriver.bundle");
    if (hevc >= 0) {
      if (ok) {
        int fd = leaf(hevc, "Contents/MacOS/AppleIntelSKLGraphicsVADriver");
        if (!matches(fd, files[1])) ok = false;
        if (fd >= 0) ::close(fd);
      }
      ::close(hevc);
    } else if (errno != ENOENT) {
      ok = false;
    }
    ::close(vendor);
  } else if (errno != ENOENT) {
    ok = false;
  }
  for (const auto& f : files) {
    if (!ok) break;
    int fd = leaf(dir, f.path);
    ok = matches(fd, f);
    if (fd >= 0) ::close(fd);
  }
  ::close(dir);
  return ok;
}
}  // namespace tuxintosh::h264
