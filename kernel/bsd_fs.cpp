// SPDX-License-Identifier: GPL-3.0-or-later

// File system calls beyond open/read/write: statfs and the mount table, directories and
// links, ownership and modes, times, extended attributes (host user.* attributes),
// getattrlist, pipes, process groups and credentials.
#include <climits>
#include <string>
#include <string_view>  // Tuxintosh: name lock stripes.
#include <functional>
#include <vector>
#include <poll.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include "darwin.h"
#include "filesec.h"
#include "archive_xattr.h"
#include "identity.h"  // Tuxintosh: kIntelMacMounts
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "arch/x86_64/image_volume.h"  // Tuxintosh
#ifdef __x86_64__
#include "arch/x86_64/authorized_open.h"  // Tuxintosh
#endif
#include "trap.h"
#include "arch/x86_64/mac_data.h"  // Tuxintosh: Data volume.
#include "signals.h"  // Tuxintosh: guest_wait_fds
#include "proc.h"
#include "shm.h"
#include "gen/trap_names.inc"
#include "cloexec.h"  // Tuxintosh

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {
namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

// Tuxintosh: macOS permits metadata access on event-only handles. Keep
// data I/O blocked. Pin a separate O_PATH reference throughout validation
// and mutation, even if the caller closes or replaces its original fd.
class EventMetadata {
  int held_ = -1;
  char name_[40]{};
 public:
  EventMetadata() = default;
  EventMetadata(const EventMetadata&) = delete;
  EventMetadata& operator=(const EventMetadata&) = delete;
  ~EventMetadata() { if (held_ >= 0) close(held_); }
  const char* file() const { return held_ >= 0 ? name_ : nullptr; }
  int bind(int fd) {
    if (fd < 0) return d::EBADF_;
    if (!d::g_macos_ssv) return 0;
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return d::err(errno);
    if (!(flags & O_PATH)) return 0;
    snprintf(name_, sizeof name_, "/proc/self/fd/%d", fd);
    held_ = open(name_, O_PATH | O_CLOEXEC);
    if (held_ < 0) return d::err(errno);
    struct stat st{};
    if (fstat(held_, &st)) return d::err(errno);
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return d::ENOTSUP_;
    if (d::is_macos_sealed_fd(held_)) return d::EROFS_;
    snprintf(name_, sizeof name_, "/proc/self/fd/%d", held_);
    return 0;
  }
};


template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
const char* gstr(uint64_t addr) { return reinterpret_cast<const char*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

// ---- mounts ---------------------------------------------------------------------------

struct Mount {
  const char* on;
  const char* type;
  const char* from;
  uint32_t flags;
  int32_t fsid;
};
// MNT_RDONLY 0x1, NOSUID 0x8, NODEV 0x10, LOCAL 0x1000, ROOTFS 0x4000, DOVOLFS 0x8000,
// DONTBROWSE 0x100000, JOURNALED 0x800000, SNAPSHOT 0x40000000
const Mount kMounts[] = {
    {"/", "apfs", "com.apple.os.update-0000000000000000@/dev/disk0s1s1", 0x1 | 0x1000 | 0x4000 | 0x8000 | 0x800000 | 0x40000000, 0x1000001},
    {"/dev", "devfs", "devfs", 0x1000 | 0x100000, 0x2000002},
    {"/private/var", "apfs", "/dev/disk0s1s2", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x800000, 0x1000002},
    {"/private/preboot", "apfs", "/dev/disk0s1s3", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x800000, 0x1000003},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1", 0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000004},
};

// Tuxintosh: use a single visible tree for file identity and the actual
// supporting mount for volume attributes. Preserve the Intel device table.
// Distinct fsid per mount (CarbonCore FileIDTree aborts on duplicate fsid).
const Mount kMacMounts[] = {
    {"/", "apfs", "/dev/disk0s1s1", 0x1000 | 0x4000 | 0x8000 | 0x800000, 0x1000001},
    {"/dev", "devfs", "devfs", 0x1000 | 0x100000, 0x2000002},
    {"/System/Volumes/Data", "apfs", "/dev/disk0s1s2", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000 | 0x800000, 0x1000002},
    {"/System/Volumes/Preboot", "apfs", "/dev/disk0s1s3", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000 | 0x800000, 0x1000003},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1", 0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000004},
};

// Tuxintosh: the root of an Intel Mac has its volumes on the APFS container disk disk1, as a
// Mac does (fwprep, intelDiskLayout). The identity names that disk.
const Mount kIntelMacMounts[] = {
    {"/", "apfs", "/dev/disk1s1", 0x1000 | 0x4000 | 0x8000 | 0x800000, 0x1000001},
    {"/dev", "devfs", "devfs", 0x1000 | 0x100000, 0x2000002},
    {"/System/Volumes/Data", "apfs", "/dev/disk1s2", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000 | 0x800000, 0x1000002},
    {"/System/Volumes/Preboot", "apfs", "/dev/disk1s3", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000 | 0x800000, 0x1000003},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1", 0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000004},
    {"/Volumes/Linux", "linuxfs", "Linux", 0x8 | 0x10 | 0x1000, path::kLinuxFsid},
};

// NSURL discovers volume capabilities by looking up the root for the
// file's fsid. Use hidden subvolumes for the case-folded trees, so this
// capability never leaks to the shared Linux mount or the rest of Data.
constexpr int32_t kFoldedBase = 0x10000c1;
constexpr bool folded_id(int32_t id) {
  return id >= kFoldedBase && id < kFoldedBase + path::kFoldedCount;
}
const Mount& folded_mount(int tree) {
  static constexpr uint32_t flags = 0x1000 | 0x8000 | 0x100000 | 0x800000;
  static const Mount volumes[] = {
      {path::kFoldedTrees[0], "apfs", "TuxintoshCase0", flags, kFoldedBase},
      {path::kFoldedTrees[1], "apfs", "TuxintoshCase1", flags, kFoldedBase + 1},
  };
  static_assert(sizeof volumes / sizeof volumes[0] == path::kFoldedCount);
  return volumes[tree];
}
// Only include directories that exist in this boot. A symlink redirects
// into its target's own volume and never adds a mount for the target.
bool present_folded_tree(int tree, char* host) {
  struct stat st;
  const char* on = path::kFoldedTrees[tree];
  return !path::resolve(on, false, host, nullptr, nullptr, true) &&
         !path::in_share(host) && !lstat(host, &st) && S_ISDIR(st.st_mode);
}

const Mount* active_mounts(int* count) {
  if (d::g_macos_ssv && !strcmp(identity::get().apfs_container, "disk1")) {
    *count = sizeof kIntelMacMounts / sizeof kIntelMacMounts[0] - !*path::linux_host();
    return kIntelMacMounts;
  }
  if (d::g_macos_ssv) {
    *count = sizeof kMacMounts / sizeof kMacMounts[0];
    return kMacMounts;
  }
  *count = sizeof kMounts / sizeof kMounts[0];
  return kMounts;
}

const Mount& mount_of(const char* guest) {
  if (const int tree = path::folded_tree(guest); tree >= 0) return folded_mount(tree);
  int n_mounts = 0;
  const Mount* ms = active_mounts(&n_mounts);
  const Mount* best = &ms[0];
  size_t best_len = 1;
  for (int i = 0; i < n_mounts; ++i) {
    const auto& m = ms[i];
    size_t n = strlen(m.on);
    if (n > best_len && strncmp(guest, m.on, n) == 0 && (guest[n] == 0 || guest[n] == '/')) {
      best = &m;
      best_len = n;
    }
  }
  return *best;
}

// Tuxintosh: a volume has one identity across stat, the mount table,
// getattrlist and pathname lookup. See Darwin sys/mount.h for the flags.
namespace images = tuxintosh::disk;
Mount image_mount(const images::Volume& v) {
  if (v.usb) {
    // Removable exFAT USB drives on macOS carry MNT_DOVOLFS | MNT_IGNORE_OWNERSHIP
    // so Finder/CoreServices can resolve and create per-volume .Trashes folders.
    return {v.on, "exfat", v.from, 0x8u | 0x10u | 0x1000u | 0x8000u | 0x00200000u, v.fsid};
  }
  return {v.on, v.hfs ? "hfs" : "apfs", v.from,
          0x1u | 0x8u | 0x10u | 0x1000u | (v.hidden ? 0x100000u : 0u), v.fsid};
}
Mount guest_mount(const char* path, images::Volume& v) {
  return v.match(path) ? image_mount(v) : mount_of(path);
}
// Tuxintosh: keep the loaded image mount and host shares separate.
Mount backing_mount(const char* guest, const char* host, const Mount& shown) {
  if (shown.fsid == tuxintosh::macdata::kRoot && tuxintosh::macdata::joined(guest) &&
      !path::in_share(host)) return mount_of(tuxintosh::macdata::kOn);
  return shown;
}
int32_t mount_dev(const char* path) {
  images::Volume v;
  return guest_mount(path, v).fsid;
}
void fill_statfs(const Mount& m, const char* host_path, uint8_t* out) {
  memset(out, 0, 2168);
  struct statfs hs{};
  statfs(host_path, &hs);
  uint32_t bsize = 4096;
  int32_t iosize = 1 << 20;
  uint64_t blocks = hs.f_blocks * hs.f_bsize / bsize, bfree = hs.f_bfree * hs.f_bsize / bsize,
           bavail = hs.f_bavail * hs.f_bsize / bsize, files = hs.f_files, ffree = hs.f_ffree;
  memcpy(out + 0, &bsize, 4);
  memcpy(out + 4, &iosize, 4);
  memcpy(out + 8, &blocks, 8);
  memcpy(out + 16, &bfree, 8);
  memcpy(out + 24, &bavail, 8);
  memcpy(out + 32, &files, 8);
  memcpy(out + 40, &ffree, 8);
  int32_t fsid[2] = {m.fsid, m.fsid == path::kLinuxFsid ? 0x67 : strcmp(m.type, "apfs") == 0 ? 0x1a : 0x13};
  memcpy(out + 48, fsid, 8);
  uint32_t type = static_cast<uint32_t>(fsid[1]), flags = m.flags;
  memcpy(out + 60, &type, 4);
  memcpy(out + 64, &flags, 4);
  strncpy(reinterpret_cast<char*>(out + 72), m.type, 15);
  strncpy(reinterpret_cast<char*>(out + 88), m.on, 1023);
  strncpy(reinterpret_cast<char*>(out + 1112), m.from, 1023);
}

int fd_guest_path(int fd, char* out) {
  char proc[64], host_path[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host_path, sizeof host_path - 1);
  if (n <= 0) return d::EBADF_;
  host_path[n] = 0;
  // Tuxintosh: path::to_guest, which knows the shared folder too.
  if (!path::to_guest(host_path, out)) strcpy(out, host_path);
  return 0;
}

// (dirfd, path) -> host path, guest path.
int at_path(int64_t dirfd, const char* g, bool follow, char* host_out, char* guest_out = nullptr,
            bool no_link_anywhere = false) {
  if (g[0] == '/' || static_cast<int32_t>(dirfd) == d::AT_FDCWD_)
    return path::resolve(g, follow, host_out, guest_out, nullptr, no_link_anywhere);
  char base[path::kMax];
  if (int e = fd_guest_path(static_cast<int>(dirfd), base)) return e;
  return path::resolve(g, follow, host_out, guest_out, base, no_link_anywhere);
}

int at(int64_t dirfd, uint64_t p, bool follow, char* host_out, char* guest_out = nullptr,
       bool no_link_anywhere = false) {
  const char* g = gstr(p);
  if (!g) return d::EFAULT_;
  return at_path(dirfd, g, follow, host_out, guest_out, no_link_anywhere);
}

// A path of the guest's as XNU's copyinstr takes it: EFAULT where it cannot be read,
// ENAMETOOLONG where it does not end within MAXPATHLEN (1024). `out` holds that many bytes.
constexpr size_t kDarwinPathMax = 1024;
int copy_in_path(uint64_t p, char* out) {
  size_t len = 0;
  while (len < kDarwinPathMax) {
    // Up to the end of a page at a time (4 KiB: no host page is smaller), so that a string
    // which ends before an unmapped page is read whole.
    size_t n = std::min<size_t>(kDarwinPathMax - len, 4096 - ((p + len) & 4095));
    if (!copy_in(out + len, p + len, n)) return d::EFAULT_;
    if (memchr(out + len, 0, n)) return 0;
    len += n;
  }
  return d::ENAMETOOLONG_;
}

// ---- getattrlist ------------------------------------------------------------------------

struct AttrOut {
  uint8_t* buf;
  uint32_t cap;
  uint32_t fixed;  // write position of fixed-size attributes
  uint32_t var;    // write position of variable data (after all fixed ones)
  // Tuxintosh: getattrlist(2) truncates the byte stream, including a split
  // fixed field or name. Keep offsets in the full record even past the limit.
  void emit(uint32_t& cursor, const void* p, uint32_t n) {
    const uint32_t aligned = (n + 3) & ~3u;
    if (cursor < cap) {
      const uint32_t bytes = std::min(n, cap - cursor);
      const uint32_t end = std::min(aligned, cap - cursor);
      if (bytes) memcpy(buf + cursor, p, bytes);
      if (end > bytes) memset(buf + cursor + bytes, 0, end - bytes);
    }
    cursor += aligned;
  }
  void put(const void* p, uint32_t n) { emit(fixed, p, n); }
  void put32(uint32_t v) { put(&v, 4); }
  void put64(uint64_t v) { put(&v, 8); }
  void ref(const void* p, uint32_t n) {  // attrreference_t {offset from itself, length}
    int32_t off = static_cast<int32_t>(var - fixed);
    uint32_t len = n;
    uint32_t pair[2] = {static_cast<uint32_t>(off), len};
    put(pair, 8);
    emit(var, p, n);  // Tuxintosh: include the part of the last value that fits.
  }
};

// Fixed sizes of the attributes in each group, by bit (0: variable, attrreference).
uint32_t cmn_size(int bit) {
  static const uint8_t k[32] = {8 /*NAME ref*/, 4, 8, 4, 4, 8, 8, 8, 4, 16, 16, 16, 16, 16, 32, 4,
                                4, 4, 4, 4, 4, 4, 8 /*EXT_SEC ref*/, 16, 16, 8, 8, 8 /*FULLPATH ref*/, 16, 4, 4, 20};
  return k[bit];
}

// Tuxintosh: keep 12 KiB of attribute scratch out of every recursive
// directory frame. Only the current file needs it, after visiting children.
[[gnu::noinline]] static void copy_clone_attributes(const char* src, const char* dst) {
  // The firmware's own attributes (not the ones the mode and owner are kept in).
  char names[4096], value[8192];
  ssize_t n = llistxattr(src, names, sizeof names);
  for (ssize_t i = 0; i < n; i += static_cast<ssize_t>(strlen(names + i)) + 1) {
    if (strncmp(names + i, "user.", 5) != 0 || strncmp(names + i, "user.idroid.", 12) == 0 ||
        !strcmp(names + i, "user.com.apple.system.Security")) continue;
    ssize_t v = lgetxattr(src, names + i, value, sizeof value);
    if (v >= 0) lsetxattr(dst, names + i, value, static_cast<size_t>(v), 0);
  }
}

static int copy_mac_attributes(const char* src, const char* dst);

// clonefile: dst becomes a copy of src, a file, a symbolic link or a whole directory tree,
// with the guest's modes, extended attributes and (unless the caller is to own the copy)
// owners. APFS shares the blocks; here a reflink is tried and otherwise the data is
// copied. Returns a Darwin errno.
// Tuxintosh: the buffers of this function are on the heap. It calls itself for each level of a
// folder tree, and on x86_64 a fast system call runs on the stack of the guest thread. With
// the path buffers and the copy buffer on the stack (about 80 KiB for each level), a worker
// thread of Google Chrome ran off its stack at the fourth level, and the process ended
// with signal 11 in the kernel's own code.
int clone_tree(const char* src, const char* dst, bool own, bool copy_acl, int depth = 0) {
  struct stat st;
  if (lstat(src, &st) != 0) return d::err(errno);
  struct stat guest = st;
  d::apply_guest_mode(guest, src, -1, false);
  if (S_ISLNK(st.st_mode)) {
    std::vector<char> target(path::kMax);  // Tuxintosh: not on the stack
    ssize_t n = readlink(src, target.data(), target.size() - 1);
    if (n < 0) return d::err(errno);
    target[static_cast<size_t>(n)] = 0;
    if (symlink(target.data(), dst) != 0) return d::err(errno);
  } else if (S_ISDIR(st.st_mode)) {
    if (depth > 64) return d::ELOOP_;
    if (mkdir(dst, (st.st_mode & 07777) | 0700) != 0) return d::err(errno);
    if (copy_acl) {
      if (int e = filesec::copy(src, dst)) { rmdir(dst); return e; }
    }
    DIR* dir = opendir(src);
    if (!dir) { int e = d::err(errno); rmdir(dst); return e; }
    int e = 0;
    while (dirent* de = readdir(dir)) {
      if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
      // Tuxintosh: not on the stack
      const std::string s2 = std::string(src) + "/" + de->d_name, d2 = std::string(dst) + "/" + de->d_name;
      if (s2.size() >= path::kMax || d2.size() >= path::kMax) { e = d::ENAMETOOLONG_; break; }
      if ((e = clone_tree(s2.c_str(), d2.c_str(), own, copy_acl, depth + 1))) break;
    }
    closedir(dir);
    if (e) return e;
  } else if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) || S_ISCHR(st.st_mode) ||
             S_ISBLK(st.st_mode)) {
    // Not a file to read: the entry itself is what is copied. A folder that holds one - the
    // installer's FIFO sits in the guest's /dev, and an app's temporary folder holds sockets -
    // used to make the whole copy fail as "not supported", which is what a folder compressed
    // in the Files app then reported. A device node needs the host's permission to make;
    // without it the entry is left out rather than failing the copy of everything else.
    if (S_ISFIFO(st.st_mode) ? mkfifo(dst, (st.st_mode & 07777) | 0600)
                             : mknod(dst, (st.st_mode & (S_IFMT | 07777)) | 0600, st.st_rdev)) {
      if (errno != EPERM) return d::err(errno);
    }
  } else if (S_ISREG(st.st_mode)) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return d::err(errno);
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (st.st_mode & 07777) | 0600);
    if (out < 0) { int e = d::err(errno); close(in); return e; }
    int e = 0;
    static std::atomic<bool> g_ficlone_unsupported{false};
    bool cloned = false;
    if (!g_ficlone_unsupported.load(std::memory_order_relaxed)) {
      // Android SELinux denies FICLONE on app_data_file / shell data mounts with EACCES
      // (and seccomp filters may return EPERM), whereas bad fd modes return EBADF in VFS.
      if (ioctl(out, 0x40049409 /*FICLONE*/, in) == 0) cloned = true;
      else if (errno == EOPNOTSUPP || errno == ENOTTY || errno == EINVAL || errno == ENOSYS ||
               errno == EACCES || errno == EPERM)
        g_ficlone_unsupported.store(true, std::memory_order_relaxed);
    }
    if (!cloned) {
      off_t left = st.st_size;
      while (left > 0 && !e) {
        ssize_t k = syscall(SYS_copy_file_range, in, nullptr, out, nullptr, static_cast<size_t>(left), 0);
        if (k > 0) { left -= k; continue; }
        if (k == 0) break;
        if (errno == EINTR) continue;
        // (not across these file systems, or not this kernel): by hand
        std::vector<char> buf(1 << 16);  // Tuxintosh: not on the stack
        ssize_t r;
        while ((r = read(in, buf.data(), buf.size())) > 0)
          if (write(out, buf.data(), static_cast<size_t>(r)) != r) { e = d::err(errno); break; }
        if (r < 0) e = d::err(errno);
        break;
      }
    }
    // cp -cRpP relies on clonefile to preserve regular-file timestamps.
    // Keep the destination pinned, including on the byte-copy fallback.
    if (!e && d::g_macos_ssv) {
      const struct timespec times[] = {st.st_atim, st.st_mtim};
      if (futimens(out, times) != 0) e = d::err(errno);
    }
    close(in);
    close(out);
    if (e) { unlink(dst); return e; }
  } else {
    return d::ENOTSUP_;
  }
  if (!S_ISLNK(st.st_mode)) {
    if (copy_acl && S_ISREG(st.st_mode)) {
      if (int e = filesec::copy(src, dst)) { unlink(dst); return e; }
    }
    if (d::g_macos_ssv && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
      if (int e = copy_mac_attributes(src, dst)) {
        if (S_ISREG(st.st_mode)) unlink(dst);
        return e;
      }
    } else {
      copy_clone_attributes(src, dst);
    }
    uint32_t gperms = guest.st_mode & 07777;
    uint32_t hperms = (st.st_mode & 07777) | (S_ISDIR(st.st_mode) ? 0700 : 0600);
    if (gperms != hperms) d::set_guest_mode(dst, -1, gperms, false);
    uint32_t fl = d::get_guest_flags(src, -1, false);
    if (d::g_macos_ssv) fl &= ~d::UF_TRACKED_;  // Tuxintosh: a clone is a new document.
    if (fl) d::set_guest_flags(dst, -1, fl, false);
  }
  if (own) d::set_owner(dst, -1, proc::cred().euid, proc::cred().egid, false, true);
  else d::set_owner(dst, -1, guest.st_uid, guest.st_gid, false, true);
  return 0;
}

uint32_t vnode_type(mode_t m) {
  if (S_ISREG(m)) return 1;
  if (S_ISDIR(m)) return 2;
  if (S_ISBLK(m)) return 3;
  if (S_ISCHR(m)) return 4;
  if (S_ISLNK(m)) return 5;
  if (S_ISSOCK(m)) return 6;
  if (S_ISFIFO(m)) return 7;
  return 0;
}

// Tuxintosh: volume and object IDs cross process boundaries. Adapted from
// iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
// A slot is a hint only. The consuming syscall checks the current mount and
// inode after releasing the stripe. Listings must not evict explicit queries.
constexpr size_t kHintSets = 1024, kHintStripes = 64;
struct InodeHint {
  uint64_t ino, epoch;
  int32_t fsid;
  char name[512];
  bool matches(int32_t fs, uint64_t id) const { return id == __atomic_load_n(&ino, __ATOMIC_ACQUIRE) && fs == fsid; }
};
struct HintSet {
  InodeHint entry[2][2];  // explicit, listed
  unsigned char next[2];
};
// Tuxintosh: keep recent directory moves without scanning the hint table per rename.
constexpr size_t kFolderMoves = 32;
struct FolderMove {
  uint64_t id;
  char old_name[512], next_name[512];
  bool exchange;
};
struct SharedHints {
  shm::Lock moves_lock;
  uint64_t epoch;
  FolderMove moves[kFolderMoves];
  struct Stripe { shm::Lock lock; uint8_t pad[60]; } stripes[kHintStripes];
  HintSet sets[kHintSets];
};
SharedHints* mac_hints = nullptr;

size_t hint_set(int32_t fsid, uint64_t ino) {
  uint64_t h = ino ^ (static_cast<uint64_t>(static_cast<uint32_t>(fsid)) * 0x9e3779b97f4a7c15ull);
  h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
  h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
  return (h ^ (h >> 31)) % kHintSets;
}

// Tuxintosh: keep independent hard-link names. A deleted name or an
// enumerated link must not obscure a verified sibling in another process.
void remember_mac_inode(int32_t fsid, uint64_t ino, const char* name, bool listed) {
  if (fsid <= 0 || ino <= 2 || !name || *name != '/') return;
  const size_t len = strnlen(name, sizeof(InodeHint::name));
  if (len == sizeof(InodeHint::name)) return;
  const size_t idx = hint_set(fsid, ino);
  shm::Hold guard(mac_hints->stripes[idx % kHintStripes].lock);
  HintSet& s = mac_hints->sets[idx];
  const unsigned type = listed ? 1 : 0;
  auto& pair = s.entry[type];
  int way = s.next[type] & 1;
  for (int i = 0; i != 2; ++i)
    if (pair[i].matches(fsid, ino) && !strcmp(pair[i].name, name)) { way = i; break; }
  InodeHint& dest = pair[way];
  const uint64_t epoch = __atomic_load_n(&mac_hints->epoch, __ATOMIC_ACQUIRE);
  if (!dest.matches(fsid, ino) || strcmp(dest.name, name)) {
    // The owner can die while holding a process-shared stripe.
    __atomic_exchange_n(&dest.ino, uint64_t{0}, __ATOMIC_ACQ_REL);
    dest.fsid = fsid;
    dest.epoch = epoch;
    memcpy(dest.name, name, len + 1);
    __atomic_store_n(&dest.ino, ino, __ATOMIC_RELEASE);
  } else {
    dest.epoch = epoch;
  }
  s.next[type] = 1 - way;
}

void remember_folder_move(const char* from, const char* to, bool exchange) {
  char old[path::kMax], next[path::kMax];
  if (!path::to_guest(from, old) || !path::to_guest(to, next) ||
      strlen(old) >= sizeof(FolderMove::old_name) || strlen(next) >= sizeof(FolderMove::next_name) ||
      !strcmp(old, next)) return;
  shm::Hold guard(mac_hints->moves_lock);
  const uint64_t id = __atomic_load_n(&mac_hints->epoch, __ATOMIC_RELAXED) + 1;
  auto& slot = mac_hints->moves[id % kFolderMoves];
  __atomic_exchange_n(&slot.id, uint64_t{0}, __ATOMIC_ACQ_REL);
  strcpy(slot.old_name, old);
  strcpy(slot.next_name, next);
  slot.exchange = exchange;
  __atomic_store_n(&slot.id, id, __ATOMIC_RELEASE);
  __atomic_store_n(&mac_hints->epoch, id, __ATOMIC_RELEASE);
}

// Only an invalidated path consults this bounded move history. No host I/O
// under either lock. Rewritten names must still pass all normal checks.
bool moved_descendant(InodeHint& h) {
  shm::Hold guard(mac_hints->moves_lock);
  const uint64_t end = __atomic_load_n(&mac_hints->epoch, __ATOMIC_ACQUIRE);
  if (end - h.epoch > kFolderMoves) return false;
  bool changed = false;
  for (uint64_t id = h.epoch + 1; id && id <= end; ++id) {
    const auto& entry = mac_hints->moves[id % kFolderMoves];
    if (__atomic_load_n(&entry.id, __ATOMIC_ACQUIRE) != id) return false;
    auto under = [&](const char* dir) {
      size_t n = strlen(dir);
      return !strncmp(dir, h.name, n) && h.name[n] == '/';
    };
    const char *old = entry.old_name, *next = entry.next_name;
    if (!under(old)) {
      if (!entry.exchange || !under(next)) continue;
      std::swap(old, next);
    }
    const size_t a = strlen(old), b = strlen(next), tail = strlen(h.name + a) + 1;
    if (b + tail > sizeof h.name) return false;
    memmove(h.name + b, h.name + a, tail);
    memcpy(h.name, next, b);
    changed = true;
  }
  return changed;
}

#ifdef __x86_64__
bool valid_mac_hint(const char* guest, int32_t fsid, uint64_t ino);
bool recall_mac_inode(int32_t fsid, uint64_t ino, char* out, size_t cap, bool joined_only = false) {
  const size_t idx = hint_set(fsid, ino);
  InodeHint names[4];
  size_t count = 0;
  {
    shm::Hold guard(mac_hints->stripes[idx % kHintStripes].lock);
    const HintSet& s = mac_hints->sets[idx];
    for (unsigned type = 0; type != 2; ++type) {
      for (unsigned k = 0; k != 2; ++k) {
        const auto& src = s.entry[type][(s.next[type] ^ 1u ^ k) & 1u];
        if (!src.matches(fsid, ino)) continue;
        size_t n = strnlen(src.name, sizeof src.name);
        if (!n || n == sizeof src.name) continue;
        names[count++] = src;
      }
    }
  }
  for (size_t i = 0; i < count; ++i) {
    auto& h = names[i];
    auto usable = [&] {
      return strlen(h.name) < cap && (!joined_only || tuxintosh::macdata::joined(h.name)) &&
             valid_mac_hint(h.name, fsid, ino);
    };
    if (!usable()) {
      if (!moved_descendant(h) || !usable()) continue;
      remember_mac_inode(fsid, ino, h.name, false);
    }
    strcpy(out, h.name);
    return true;
  }
  return false;
}
#endif

bool remember_moved(const char* host) {
  if (!mac_hints || (path::in_share(host) && !path::in_linux(host))) return false;
  char guest[path::kMax];
  struct stat st;
  if (!path::to_guest(host, guest) || lstat(host, &st)) return false;
  remember_mac_inode(mount_dev(guest), tuxintosh::macdata::object_id(st), guest, false);
  return S_ISDIR(st.st_mode);
}

// Lock-free-across-fork (fsid, inode) -> guest path cache populated by getattrlist so
// fsgetpath / fsgetpath_ext can resolve in-process NSURL bookmarks back to real paths.
constexpr size_t kInoCacheSize = 512;
struct InoCacheSlot {
  std::atomic<uint32_t> seq{0};  // even = stable, odd = writing
  uint64_t key = 0;
  char path[256]{};
};
InoCacheSlot g_ino_cache[kInoCacheSize];

uint64_t ino_key(int32_t fsid, uint64_t ino) {
  return (static_cast<uint64_t>(static_cast<uint32_t>(fsid)) << 48) ^ ino;
}

void record_inode_path(int32_t fsid, uint64_t ino, const char* guest_path, bool listed = false) {
  if (mac_hints) {
    remember_mac_inode(fsid, ino, guest_path, listed);
    return;
  }
  if (!guest_path || guest_path[0] != '/' || ino <= 2) return;
  size_t len = strlen(guest_path);
  if (len >= sizeof(InoCacheSlot::path)) return;
  uint64_t k = ino_key(fsid, ino);
  InoCacheSlot& s = g_ino_cache[k % kInoCacheSize];
  uint32_t v = s.seq.load(std::memory_order_relaxed);
  if (v & 1) return;  // another thread is writing this slot
  if (!s.seq.compare_exchange_strong(v, v + 1, std::memory_order_acquire)) return;
  s.key = k;
  memcpy(s.path, guest_path, len + 1);
  s.seq.store(v + 2, std::memory_order_release);
}

// Tuxintosh: document tracking from iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
// Serialize read-modify-write operations on one inode across processes:
// lowering the creation time must keep the earliest time, and a flag
// compare-and-swap must see other writers, including chflags.
constexpr size_t kAttrStripes = 64, kNameStripes = 512;
struct AttrStripe {
  shm::Lock lock;
  uint8_t pad[60];
};
AttrStripe* g_attr_stripes = nullptr;
class AttrHold {
 public:
  explicit AttrHold(const struct stat& st, const struct stat* other = nullptr) {
    auto stripe = [](const struct stat& s) {
      return (s.st_ino ^ (static_cast<uint64_t>(s.st_dev) * 0x9e3779b97f4a7c15ull)) % kAttrStripes;
    };
    size_t a = stripe(st);
    lock(a, other ? stripe(*other) : a);
  }
  // The second set protects names during replacement. Always acquire
  // these before inode locks so independent directories remain concurrent.
  AttrHold(const char* from, const char* to) {
    auto stripe = [](const char* name) {
      return kAttrStripes + std::hash<std::string_view>{}(name) % kNameStripes;
    };
    if (from) lock(stripe(from), stripe(to));
  }
  ~AttrHold() {
    if (second_) second_->unlock();
    if (first_) first_->unlock();
  }
  AttrHold(const AttrHold&) = delete;
  AttrHold& operator=(const AttrHold&) = delete;

 private:
  void lock(size_t a, size_t b) {
    if (!g_attr_stripes) return;
    // Renames can exchange any two names, in either order.
    first_ = &g_attr_stripes[std::min(a, b)].lock;
    if (a != b) second_ = &g_attr_stripes[std::max(a, b)].lock;
    first_->lock();
    if (second_) second_->lock();
  }
  shm::Lock *first_ = nullptr, *second_ = nullptr;
};

// Tuxintosh: only the private Mac volume has a document store and a
// persistent allocator. Never assign a portable identity to a host share,
// an attached disk image or an unrelated descriptor.
bool document_volume(const char* host_path) {
  char guest[path::kMax];
  if (path::in_share(host_path) || !path::to_guest(host_path, guest)) return false;
  images::Volume image;
  const Mount m = guest_mount(guest, image);
  return !images::image_id(m.fsid) && (m.fsid == 0x1000001 || m.fsid == 0x1000002) &&
         !d::is_macos_sealed_guest_path(guest);
}
bool document_volume_fd(int fd) {
  char proc[32], file[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  const ssize_t n = readlink(proc, file, sizeof file);
  if (n <= 0 || n >= static_cast<ssize_t>(sizeof file)) return false;
  file[n] = 0;
  return document_volume(file);
}
// Clone each large value independently. Never copy an internal reference
// across volumes or let replacing an attribute affect a different inode.
static int copy_mac_attributes(const char* src, const char* dst) {
  filesec::Pin from(open(src, O_PATH | O_NOFOLLOW | O_CLOEXEC));
  if (from.fd < 0) return d::err(errno);
  filesec::Pin to(open(dst, O_PATH | O_NOFOLLOW | O_CLOEXEC));
  if (to.fd < 0) return d::err(errno);
  struct stat a{}, b{};
  if (fstat(from.fd, &a) || fstat(to.fd, &b)) return d::err(errno);
  if (S_ISLNK(a.st_mode) || S_ISLNK(b.st_mode)) return d::ELOOP_;
  if (!document_volume_fd(from.fd)) {
    copy_clone_attributes(src, dst);
    return 0;
  }
  char source[40], target[40];
  snprintf(source, sizeof source, "/proc/self/fd/%d", from.fd);
  snprintf(target, sizeof target, "/proc/self/fd/%d", to.fd);
  const bool local = document_volume_fd(to.fd);
  AttrHold lock(a, &b);
  return archive_xattr::clone(source, target, local);
}

int32_t tracking_mount(const char* file) {
  char guest[path::kMax];
  if (!path::to_guest(file, guest)) return 0;
  // A rename from a staging directory or a firmlinked Data tree (/Users,
  // /Applications, /Library, /private, /opt) still lives on the same backing
  // Data volume as /System/Volumes/Data (e.g. /System/Volumes/Data/.Trashes).
  const int32_t dev = mount_dev(guest);
  if (folded_id(dev)) return tuxintosh::macdata::kData;
  if (dev == tuxintosh::macdata::kRoot && tuxintosh::macdata::joined(guest) &&
      !path::in_share(file))
    return tuxintosh::macdata::kData;
  return dev;
}

// The caller holds the inode stripe. Older Data trees may already have
// UF_TRACKED set without an ID. Allocate once, even on the first lookup.
int document_flags(int fd, uint32_t* flags, uint32_t* id, bool finish = false, bool* readable = nullptr) {
  if (int e = d::read_guest_flags(nullptr, fd, true, flags, id, finish, readable)) return e;
  if (!(*flags & d::UF_TRACKED_) || *id) return 0;
  if (!document_volume_fd(fd)) return d::ENOTSUP_;  // Tuxintosh
  char file[32];
  snprintf(file, sizeof file, "/proc/self/fd/%d", fd);
  if (int e = d::set_guest_flags(file, -1, *flags)) return e;
  if (int e = d::read_guest_flags(nullptr, fd, true, flags, id)) return e;
  return *id ? 0 : d::EIO_;
}

// Unlink must not let a new inode take a name between staging and rename.
// Finish interrupted saves first while the original name is still visible
// through /proc/self/fd, including when another process keeps the file open.
Sys unlink_file(const char* name) {
  if (!d::g_macos_ssv || path::in_share(name)) return host(path::unlink_file(name));
  AttrHold order(name, name);
  int fd = open(name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return Sys::fail(d::err(errno));
  struct stat st;
  int e = fstat(fd, &st) ? d::err(errno) : 0;
  if (!e && S_ISREG(st.st_mode)) {
    AttrHold hold(st);
    uint32_t flags;
    e = d::read_guest_flags(nullptr, fd, true, &flags, nullptr, true);
  }
  close(fd);
  if (e) return Sys::fail(e);
  return host(path::unlink_file(name));
}

// A document ID follows an ordinary move. A safe save instead replaces
// the contents behind an existing name: NSData uses rename, NSFileVersion
// swaps a temporary file with the document. Keep the ID at that name.
Sys rename_files(const char* from, const char* to, unsigned flags) {
  auto perform = [&] {
    return host(flags ? syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, flags) : rename(from, to));
  };
  const bool swap = flags & 2u;  // RENAME_EXCHANGE
  if (!d::g_macos_ssv) return perform();
  // Tuxintosh: preserve share separation and guest mount boundaries.
  if (path::in_linux(from) != path::in_linux(to) || path::in_share(from) != path::in_share(to)) return Sys::fail(d::EXDEV_);
  if (path::in_share(from)) return perform();
  if (tracking_mount(from) != tracking_mount(to)) return Sys::fail(d::EXDEV_);
  // A second save to the same name must pin the new target, not the
  // previous one. The inode locks alone cannot serialize that lookup.
  AttrHold order(from, to);
  // Pin both objects: a second rename must not transfer a document ID to
  // an unrelated replacement. O_PATH also leaves guest record locks alone.
  struct File {
    int fd;
    char proc[32];
    struct stat st;
    uint32_t flags = 0, id = 0;
    bool readable = false;
    explicit File(const char* path) : fd(open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC)) {
      if (fd >= 0) snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    }
    ~File() { if (fd >= 0) close(fd); }
    bool regular() const { return fd >= 0 && S_ISREG(st.st_mode) && st.st_nlink == 1; }
    bool at(const char* path) const {
      struct stat now;
      return !lstat(path, &now) && now.st_ino == st.st_ino && now.st_dev == st.st_dev;
    }
    int read() { return document_flags(fd, &flags, &id, true, &readable); }
    int stage(uint32_t next) const { return d::stage_guest_flags(proc, flags, id, next); }
    void finish() {
      // Compaction is optional once the syscall decided which pair is
      // visible. A failed cleanup is retried before the next move.
      d::read_guest_flags(nullptr, fd, true, &flags, &id, true);
    }
  };
  File src(from);
  if (src.fd < 0) return Sys::fail(d::err(errno));
  File dst(to);
  if (dst.fd < 0 && errno != ENOENT) return Sys::fail(d::err(errno));
  if (fstat(src.fd, &src.st) || (dst.fd >= 0 && fstat(dst.fd, &dst.st))) return Sys::fail(d::err(errno));
  const bool source = src.regular(), target = dst.regular();
  if (!source && !(target && swap)) return perform();
  AttrHold hold(source ? src.st : dst.st, source && target ? &dst.st : nullptr);
  // Reconcile any earlier interrupted save before changing a name, even
  // when the new name does not exist or is on another guest volume.
  if (source) {
    if (int e = src.read()) return Sys::fail(e);
  }
  if (target && (source || swap)) {
    if (int e = dst.read()) return Sys::fail(e);
  }
  if (!source || !target || (flags & 1u) || src.st.st_ino == dst.st.st_ino ||
      (!dst.id && !swap) || src.id == dst.id) return perform();
  if (!src.at(from) || !dst.at(to)) return Sys::fail(d::EAGAIN_);
  if (!document_volume(from) || !document_volume(to)) return Sys::fail(d::ENOTSUP_);  // Tuxintosh
  // Both sides must be able to recover a staged record, even if the second write fails.
  if (!src.readable || !dst.readable) return Sys::fail(d::EACCES_);

  if (int e = src.stage(dst.id)) return Sys::fail(e);
  int e = dst.stage(swap ? src.id : 0);
  Sys result = e ? Sys::fail(e) : perform();
  src.finish();
  if (!e) dst.finish();
  return result;
}

constexpr uint64_t kFsoptNoFollow = 0x1, kFsoptUtimesNull = 0x400, kFsoptNoFollowAny = 0x800,
                   kFsoptResolveBeneath = 0x1000;

// Tuxintosh: record widths shared by successful and failed entries. Darwin
// sys/attr.h and getattrlistbulk(2) require NAME and RETURNED_ATTRS, with
// the optional ERROR word immediately after the returned attribute set.
constexpr uint8_t kDir[6] = {4, 4, 4, 8, 4, 8};
constexpr uint8_t kFile[14] = {4, 8, 8, 4, 4, 4, 4, 4, 8, 8, 8, 0, 8, 8};
constexpr uint8_t kExt[13] = {0, 0, 8, 8, 8, 8, 4, 8, 8, 8, 8, 4, 4};
constexpr uint32_t kBulkRequired = 0x80000001u;
constexpr uint32_t kEntryError = 0x20000000u;

// Tuxintosh: no file metadata is valid for a failed lookup. In packed
// mode reserve zeroed space for the other requested fields. Omit groups
// for the opposite object type, as in a successful entry.
uint32_t bulk_error_record(uint8_t* record, size_t capacity, const uint32_t* al, uint64_t flags,
                           const char* name, unsigned type, int error) {
  uint32_t fixed = 4 + 20 + 4 + 8;  // length, returned set, error, name reference
  if (flags & 0x8) {
    for (int b = 1; b < 31; ++b)
      if (b != 29 && (al[1] & (1u << b))) fixed += cmn_size(b);
    if (type == DT_DIR) {
      for (int b = 0; b < 6; ++b)
        if (al[3] & (1u << b)) fixed += kDir[b];
    } else if (type != DT_UNKNOWN) {
      for (int b = 0; b < 14; ++b)
        if (al[4] & (1u << b)) fixed += kFile[b];
    }
    if (flags & 0x20) {
      for (int b = 2; b < 13; ++b)
        if (al[5] & (1u << b)) fixed += kExt[b];
    }
  }
  const size_t bytes = strlen(name) + 1;
  if (fixed > capacity || bytes > capacity - fixed || capacity > UINT32_MAX) return 0;
  memset(record, 0, fixed);
  AttrOut out{record, static_cast<uint32_t>(capacity), 4, fixed};
  const uint32_t set[5] = {kBulkRequired | kEntryError, 0, 0, 0, 0};
  out.put(set, sizeof set);
  out.put32(static_cast<uint32_t>(error));
  out.ref(name, static_cast<uint32_t>(bytes));
  return out.var;
}

// Tuxintosh: the caller's bitmap is a single snapshot for all records,
// including a retry that needs storage larger than the fast buffer.
Sys pack_getattrlist(const char* host_path, const char* guest_path, const uint32_t* al, uint64_t buf,
                     uint64_t size, uint64_t options, int fd = -1, bool dir_only = false,
                     bool listed = false) {
  uint32_t common = al[1], vol = al[2], dir = al[3], file = al[4];
  ILOG(kTrap, "  getattrlist %s common %#x vol %#x dir %#x file %#x fork %#x opts %#llx size %llu", guest_path, common,
       vol, dir, file, al[5], (unsigned long long)options, (unsigned long long)size);
  const bool nofollow = !dir_only && (options & (kFsoptNoFollow | kFsoptNoFollowAny)) != 0;
  // Tuxintosh: document tracking from iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
  // A name can be replaced between stat and the document ID query. Pin
  // the same inode for both, including no-follow bulk directory entries.
  struct Pin {
    int fd = -1;
    ~Pin() { if (fd >= 0) close(fd); }
  } pin;
  // Tuxintosh: count as a document query only with FSOPT_ATTR_CMN_EXTENDED.
  const bool want_document = d::g_macos_ssv && (options & 0x20) && (common & 0x100000) &&
                             document_volume(host_path);
  const bool want_acl = (common & 0x400000) && d::g_macos_ssv &&
                        (fd >= 0 || document_volume(host_path));
  const char* locked_path = fd < 0 && (want_document || want_acl) ? host_path : nullptr;
  AttrHold order(locked_path, locked_path);
  if ((want_document || want_acl) && fd >= 0) {
    // Tuxintosh: pin the object, even if another thread recycles this fd.
    char proc[32];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    pin.fd = open(proc, O_PATH | O_CLOEXEC);
    if (pin.fd < 0) return Sys::fail(d::err(errno));
    fd = pin.fd;
  }
  if (locked_path) {
    pin.fd = open(host_path, O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
    if (pin.fd < 0) return Sys::fail(d::err(errno));
    fd = pin.fd;
  }
  struct stat st;
  int r = fd >= 0 ? fstat(fd, &st) : nofollow ? lstat(host_path, &st) : stat(host_path, &st);
  if (r != 0) return Sys::fail(d::err(errno));
  if (dir_only && !S_ISDIR(st.st_mode)) return Sys::fail(d::ENOTDIR_);
  // Tuxintosh: keep ATTR_CMN_USERACCESS consistent with access(2) here,
  // including when neither the owner nor the mode was requested separately.
  const bool apps_access = (common & 0x200000u) && S_ISDIR(st.st_mode) &&
                           d::mac_applications_dir(host_path, fd);
  bool need_owner = apps_access || (common & (0x8000u | 0x10000u)) != 0;
  bool need_mode = apps_access || (common & 0x20000u) != 0;
  if (pin.fd >= 0 && !S_ISLNK(st.st_mode) && (need_owner || need_mode)) {
    // O_PATH cannot use fgetxattr. Keep owner and mode on this same inode.
    char proc[32];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    d::apply_guest_mode(st, proc, -1, true, need_owner, need_mode);
  } else {
    d::apply_guest_mode(st, host_path, fd, !nofollow, need_owner, need_mode);
  }
  bool returned = common & 0x80000000u;
  const uint32_t kCmnKnown = 0x7FFFFFFFu, kDirKnown = 0x3F, kFileKnown = 0x37FF & ~0x800u;
  uint32_t vol_known = 0x80000000u | 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 |
                       0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x40000 |
                       0x80000 | 0x100000 | 0x200000 | 0x400000 | 0x800000 | 0x10000000 | 0x20000000 | 0x40000000;
  if (!returned && ((common & ~kCmnKnown) || (dir & ~kDirKnown) || (file & ~kFileKnown) || (vol & ~vol_known))) {
    ILOG(kMissing, "getattrlist %s: unsupported attrs common %#x vol %#x dir %#x file %#x", guest_path,
         common & ~kCmnKnown, vol & ~vol_known, dir & ~kDirKnown, file & ~kFileKnown);
    return Sys::fail(d::EINVAL_);
  }
  bool is_dir = S_ISDIR(st.st_mode);
  uint32_t rc = common & kCmnKnown, rv = vol & vol_known, rd = is_dir ? dir & kDirKnown : 0,
           rf = is_dir ? 0 : file & kFileKnown;
  // Size of the fixed part, to place variable data after it.
  uint32_t fixed = 4 + (returned ? 20 : 0);
  for (int b = 0; b < 31; ++b)
    if (rc & (1u << b)) fixed += (cmn_size(b) + 3) & ~3u;
  // (FSTYPE .. MAXOBJCOUNT, MOUNTPOINT, NAME, MOUNTFLAGS, MOUNTEDDEVICE, ENCODINGSUSED,
  // CAPABILITIES, UUID, MOUNTEXTFLAGS, FSTYPENAME, FSSUBTYPE, OWNER, SPACEUSED, 24..27
  // unused, QUOTA_SIZE, RESERVED_SIZE, ATTRIBUTES)
  static const uint8_t kVol[31] = {4, 4, 8, 8, 8, 8, 8, 4, 4, 4, 4, 4, 8, 8, 4, 8, 8, 32, 16, 4, 8, 4, 4, 8,
                                   0, 0, 0, 0, 8, 8, 40};
  for (int b = 0; b < 31; ++b)
    if (rv & (1u << b)) fixed += kVol[b];
  for (int b = 0; b < 6; ++b)
    if (rd & (1u << b)) fixed += kDir[b];
  for (int b = 0; b < 14; ++b)
    if (rf & (1u << b)) fixed += kFile[b];
  // Tuxintosh: with FSOPT_ATTR_CMN_EXTENDED the fork word holds more common attributes
  // (ATTR_CMNEXT_*, <sys/attr.h>): RELPATH, PRIVATESIZE, LINKID, NOFIRMLINKPATH, REALDEVID,
  // REALFSID, CLONEID, EXT_FLAGS, RECURSIVE_GENCOUNT, ATTRIBUTION_TAG, CLONE_REFCNT, from
  // bit 2. A caller that asks for one reads its place in the buffer (fseventsd reads the
  // reference of NOFIRMLINKPATH), so none is left out.
  const uint32_t rx = (options & 0x20 /*FSOPT_ATTR_CMN_EXTENDED*/) ? al[5] & 0x1FFCu : 0;
  for (int b = 0; b < 13; ++b)
    if (rx & (1u << b)) fixed += kExt[b];

  // Tuxintosh: Darwin requires at least the length word. An oversized
  // user count must not wrap into a smaller capacity.
  if (size < sizeof(uint32_t)) return Sys::fail(d::ERANGE_);
  AttrOut o{gp<uint8_t>(buf), static_cast<uint32_t>(std::min<uint64_t>(size, UINT32_MAX)), 4, fixed};
  // ATTR_CMN_ERROR comes right after the returned set, out of bit order, and only when
  // the caller cannot tell from the returned set what is there (no returned set asked
  // for, or FSOPT_PACK_INVAL_ATTRS): otherwise it is neither packed nor reported, though
  // its four bytes stay counted in the fixed part (XNU's attr_pack_common).
  const bool error_packed = (rc & 0x20000000u) && (!returned || (options & 0x8 /*FSOPT_PACK_INVAL_ATTRS*/));
  if (returned) {
    uint32_t set[5] = {(error_packed ? rc : rc & ~0x20000000u) | 0x80000000u, rv, rd, rf, rx};
    o.put(set, 20);
  }
  if (error_packed) o.put32(0);
  const char* name = strrchr(guest_path, '/');
  name = name && name[1] ? name + 1 : guest_path;
  images::Volume image;  // Tuxintosh
  const Mount shown = guest_mount(guest_path, image);
  Mount mnt = backing_mount(guest_path, host_path, shown);
  const bool joined = shown.fsid != mnt.fsid;
  const bool hfs_image = images::image_id(mnt.fsid) && image.hfs;
  bool sealed_sys = strcmp(mnt.on, "/") == 0 && d::is_macos_sealed_guest_path(guest_path);
  if (sealed_sys) mnt.flags |= 0x1u | 0x40000000u;  // MNT_RDONLY | MNT_SNAPSHOT
  // Tuxintosh: document tracking from iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
  uint32_t flags = 0, document = 0;
  if (want_document && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
    AttrHold hold(st);
    if (int e = document_flags(fd, &flags, &document)) return Sys::fail(e);
  } else if (rc & 0x40000) {
    flags = d::get_guest_flags(fd >= 0 ? nullptr : host_path, fd, !nofollow);
  }
  // A volume's root directory is object 2 (its parent 1), as on APFS: callers walk up
  // through parent ids until they meet it.
  bool vol_root = strcmp(guest_path, mnt.on) == 0 || (!guest_path[0] && !mnt.on[1]);
  // Tuxintosh: packing uses a guest object ID. The pinned host stat stays intact.
  const uint64_t object = vol_root ? 2 : tuxintosh::macdata::object_id(st);
  if (!vol_root) record_inode_path(shown.fsid, object, guest_path, listed);
  uint64_t parent_ino = vol_root ? 1 : 2;
  if (!vol_root && (rc & (0x80u | 0x4000000u))) {
    const char* slash = strrchr(guest_path, '/');
    if (slash && slash > guest_path) {
      char pg[path::kMax], ph[path::kMax];
      size_t plen = static_cast<size_t>(slash - guest_path);
      if (plen < sizeof pg) {
        memcpy(pg, guest_path, plen);
        pg[plen] = 0;
        if (strcmp(pg, shown.on) == 0) {
          parent_ino = 2;
        } else if (path::resolve(pg, true, ph) == 0) {
          struct stat pst{};
          if (stat(ph, &pst) == 0) {
            parent_ino = tuxintosh::macdata::object_id(pst);
            record_inode_path(shown.fsid, parent_ino, pg, true);
          }
        }
      }
    }
  }
  auto ts = [&](const struct timespec& t) { int64_t v[2] = {t.tv_sec, t.tv_nsec}; o.put(v, 16); };
  const bool real_dev = (options & 0x200u /*FSOPT_RETURN_REALDEV*/) != 0;
  const int32_t dev_fsid = real_dev ? mnt.fsid : shown.fsid;
  for (int b = 0; b < 31; ++b) {
    if (!(rc & (1u << b))) continue;
    switch (1u << b) {
      case 0x1: o.ref(name, static_cast<uint32_t>(strlen(name) + 1)); break;
      case 0x2: o.put32(static_cast<uint32_t>(dev_fsid)); break;  // DEVID: the fsid's first word
      case 0x4: { int32_t f[2] = {dev_fsid, mnt.fsid == path::kLinuxFsid ? 0x67 : hfs_image ? 0x13 : 0x1a}; o.put(f, 8); break; }
      case 0x8: o.put32(vnode_type(st.st_mode)); break;
      case 0x10: o.put32(29 /*VT_APFS*/); break;
      case 0x20: case 0x40: o.put64(object); break;
      case 0x80: o.put64(parent_ino); break;
      case 0x100: o.put32(0); break;
      case 0x200: ts(st.st_ctim); break;
      case 0x400: ts(st.st_mtim); break;
      case 0x800: ts(st.st_ctim); break;
      case 0x1000: ts(st.st_atim); break;
      case 0x2000: { struct timespec z{}; ts(z); break; }
      case 0x4000: { uint8_t z[32] = {}; o.put(z, 32); break; }
      case 0x8000: o.put32(st.st_uid); break;   // owner
      case 0x10000: o.put32(st.st_gid); break;  // group
      case 0x20000: o.put32(st.st_mode & 0177777); break;  // ACCESSMASK: va_mode, type bits included
      case 0x40000: o.put32(flags); break;
      case 0x80000: o.put32(0); break;  // Tuxintosh: generation is still unknown.
      case 0x100000: o.put32(document); break;
      case 0x200000: {  // Tuxintosh: user access, R|W|X
        const auto& cr = proc::cred();
        o.put32(apps_access ? d::guest_access_bits(st, host_path, fd, cr.euid, cr.egid) : 7);
        break;
      }
      case 0x400000: {  // ATTR_CMN_EXTENDED_SECURITY
        filesec::Value value;
        if (want_acl) {
          if (int e = filesec::read(host_path, fd, !nofollow, value)) return Sys::fail(e);
        }
        o.ref(value.data.data(), static_cast<uint32_t>(value.data.size()));
        break;
      }
      case 0x800000: case 0x1000000: { uint8_t z[16] = {}; o.put(z, 16); break; }
      case 0x2000000: o.put64(object); break;
      case 0x4000000: o.put64(parent_ino); break;
      case 0x8000000: o.ref(guest_path, static_cast<uint32_t>(strlen(guest_path) + 1)); break;
      case 0x10000000: ts(st.st_ctim); break;
      case 0x20000000: break;  // placed first, above
      // DATA_PROTECT_FLAGS: class D (no protection), what F_GETPROTECTIONCLASS answers.
      // Nothing here is encrypted per class; a file whose class reads as unset (0) fails
      // the checks of those that keep their files readable while locked (PosterBoard
      // takes its data store as broken and shows no wallpaper).
      case 0x40000000: o.put32(4); break;
    }
  }
  if (rv) {
    struct statfs hs{};
    statfs(host_path, &hs);
    uint64_t total = hs.f_blocks * hs.f_bsize, freeb = hs.f_bfree * hs.f_bsize, avail = hs.f_bavail * hs.f_bsize;
    // Not in the order of their bits: SPACEUSED follows SPACEAVAIL, the three of the top
    // come before FSTYPENAME, and OWNER before FSSUBTYPE (tests/abi/volattr.c finds XNU's
    // order from pairs of them).
    static const uint8_t kVolOrder[] = {0, 1, 2, 3, 4, 23, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
                                        18, 19, 28, 29, 30, 20, 22, 21};
    for (int b : kVolOrder) {
      if (!(rv & (1u << b))) continue;
      switch (1u << b) {
        case 0x1: o.put32(mnt.fsid == path::kLinuxFsid ? 0x67 : hfs_image ? 0x13 : 0x1a); break;
        case 0x2: o.put32(0x4244); break;
        case 0x4: o.put64(total); break;
        case 0x8: o.put64(freeb); break;
        case 0x10: o.put64(avail); break;
        case 0x20: case 0x40: o.put64(4096); break;
        case 0x80: o.put32(1 << 20); break;
        case 0x100: case 0x200: case 0x400: case 0x800: o.put32(0); break;
        case 0x1000: o.ref(mnt.on, static_cast<uint32_t>(strlen(mnt.on) + 1)); break;
        case 0x2000: {
          const char* vn = (d::g_macos_ssv && mnt.fsid == 0x1000001) ? "Macintosh HD" : "Data";
          if (mnt.fsid == path::kLinuxFsid) vn = "Linux";
          if (folded_id(mnt.fsid)) vn = strrchr(mnt.on, '/') + 1;
          if (images::image_id(mnt.fsid)) vn = mnt.on + 9;  // Tuxintosh
          o.ref(vn, static_cast<uint32_t>(strlen(vn) + 1));
          break;
        }
        case 0x4000: o.put32(mnt.flags); break;
        case 0x8000: o.ref(mnt.from, static_cast<uint32_t>(strlen(mnt.from) + 1)); break;
        case 0x10000: o.put64(0); break;
        case 0x20000: {
          // capabilities: format, interfaces (valid masks then values)
          // As APFS on iOS: persistent ids, symlinks, hard links, sparse, zero runs, case
          // sensitive and preserving, fast statfs, 2TB, hidden files, decmpfs, 64-bit ids.
          // Omit VOL_CAP_FMT_PATH_FROM_ID (0x4000) on macOS where ATTR_CMN_PARENTID returns 2
          // so LaunchServices and NSURL bookmarks store real paths instead of collapsing to "/".
          const uint32_t fmt_caps = 0x1 | 0x2 | 0x4 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 |
                                    0x2000 | (d::g_macos_ssv ? 0u : 0x4000u) | 0x10000 | 0x20000 |
                                    (sealed_sys ? 0x02000000u /*VOL_CAP_FMT_SEALED*/ : 0u);
          uint32_t caps[8] = {fmt_caps,
                              0x2 | 0x8 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x4000 | 0x10000 | 0x40000 |
                                  0x80000,
                              0, 0, 0xffffffffu, 0xffffffffu, 0, 0};
          if (folded_id(mnt.fsid)) caps[0] &= ~0x100u;  // CASE_SENSITIVE only
          if (mnt.fsid == path::kLinuxFsid || (images::image_id(mnt.fsid) && image.usb)) {
            // The projection and removable USB volumes have real file data,
            // but no hard links, decmpfs, volume rename, extended ACLs or clonefile.
            // Don't ask Finder to use a forced clone for Duplicate.
            caps[0] &= ~(0x4u | 0x10000u);
            caps[1] &= ~(0x80u | 0x400u | 0x10000u);
          }
          o.put(caps, 32);
          break;
        }
        case 0x40000: { uint8_t u[16] = {static_cast<uint8_t>(mnt.fsid)}; if (images::image_id(mnt.fsid)) memcpy(u, &mnt.fsid, 4); o.put(u, 16); break; }
        case 0x80000: o.put32(0); break;                 // MOUNTEXTFLAGS
        case 0x100000: o.ref(mnt.type, static_cast<uint32_t>(strlen(mnt.type)+1)); break;          // FSTYPENAME
        case 0x200000: o.put32(0); break;                // FSSUBTYPE
        case 0x400000: o.put32(0); break;                // OWNER: root
        case 0x800000: o.put64(total - freeb); break;    // SPACEUSED
        case 0x10000000: case 0x20000000: o.put64(0); break;  // QUOTA_SIZE, RESERVED_SIZE
        case 0x40000000: {
          // ATTRIBUTES: valid then native attribute sets (common, vol, dir, file, fork)
          uint32_t sets[10] = {kCmnKnown, vol_known, kDirKnown, kFileKnown, 0,
                               kCmnKnown, vol_known, kDirKnown, kFileKnown, 0};
          o.put(sets, 40);
          break;
        }
      }
    }
  }
  if (rd) {
    for (int b = 0; b < 6; ++b) {
      if (!(rd & (1u << b))) continue;
      switch (1u << b) {
        case 0x1: o.put32(static_cast<uint32_t>(st.st_nlink)); break;
        case 0x2: {
          uint32_t n = 0;
          if (DIR* dd = opendir(host_path)) {
            while (dirent* e = readdir(dd))
              if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++n;
            closedir(dd);
          }
          o.put32(n);
          break;
        }
        case 0x4: o.put32(vol_root ? 1 : 0); break;
        case 0x8: o.put64(static_cast<uint64_t>(st.st_blocks) * 512); break;
        case 0x10: o.put32(4096); break;
        case 0x20: o.put64(static_cast<uint64_t>(st.st_size)); break;
      }
    }
  }
  if (rf) {
    for (int b = 0; b < 14; ++b) {
      if (!(rf & (1u << b))) continue;
      switch (1u << b) {
        case 0x1: o.put32(static_cast<uint32_t>(st.st_nlink)); break;
        case 0x2: case 0x200: o.put64(static_cast<uint64_t>(st.st_size)); break;
        case 0x4: case 0x400: o.put64(static_cast<uint64_t>(st.st_blocks) * 512); break;
        case 0x8: case 0x10: o.put32(4096); break;
        case 0x20:  // ATTR_FILE_DEVTYPE
          o.put32(static_cast<uint32_t>(d::dev_from_linux(st.st_rdev)));
          break;
        case 0x40: o.put32(0); break;
        case 0x80: o.put32(1); break;
        case 0x100: o.ref("", 0); break;
        case 0x1000: case 0x2000: o.put64(0); break;
      }
    }
  }
  for (int b = 2; b < 13; ++b) {  // Tuxintosh: ATTR_CMNEXT_*
    if (!(rx & (1u << b))) continue;
    switch (1u << b) {
      case 0x4: {  // Tuxintosh: a volume-relative path starts at its own root.
        const char* rel = guest_path;
        if (vol_root) rel = "/";
        else if (!joined && mnt.on[1] && !strncmp(rel, mnt.on, strlen(mnt.on)))
          rel += strlen(mnt.on);
        if (!d::g_macos_ssv) while (*rel == '/') ++rel;
        o.ref(rel, static_cast<uint32_t>(strlen(rel) + 1));
        break;
      }
      case 0x20: {  // Tuxintosh: ATTR_CMNEXT_NOFIRMLINKPATH
        if (!joined) {
          o.ref(guest_path, static_cast<uint32_t>(strlen(guest_path) + 1));
          break;
        }
        char full[path::kMax + sizeof tuxintosh::macdata::kOn];
        const int len = snprintf(full, sizeof full, "%s%s", mnt.on, guest_path);
        if (len < 0 || static_cast<size_t>(len) >= sizeof full) return Sys::fail(d::ENAMETOOLONG_);
        o.ref(full, static_cast<uint32_t>(len + 1));
        break;
      }
      case 0x10: o.put64(object); break;                        // LINKID
      case 0x40: o.put32(static_cast<uint32_t>(mnt.fsid)); break;  // REALDEVID
      case 0x80: { int32_t f[2] = {mnt.fsid, mnt.fsid == path::kLinuxFsid ? 0x67 : hfs_image ? 0x13 : 0x1a}; o.put(f, 8); break; }  // REALFSID
      case 0x800: case 0x1000: o.put32(0); break;                  // ATTRIBUTION_TAG, CLONE_REFCNT
      default: o.put64(0); break;  // PRIVATESIZE, CLONEID, EXT_FLAGS, RECURSIVE_GENCOUNT
    }
  }
  // Tuxintosh: clear any reserved slot for an omitted ATTR_CMN_ERROR,
  // and count the available prefix even if only alignment padding was cut.
  const uint32_t fixed_end = std::min(fixed, o.cap);
  if (o.fixed < fixed_end) memset(o.buf + o.fixed, 0, fixed_end - o.fixed);
  const uint32_t total = (options & 0x4 /*FSOPT_REPORT_FULLSIZE*/) ? o.var : std::min(o.var, o.cap);
  memcpy(o.buf, &total, sizeof total);
  return Sys::ok();
}

// Tuxintosh: copy the caller's bitmap before using any field.
Sys do_getattrlist(const char* host_path, const char* guest_path, uint64_t alist, uint64_t buf,
                   uint64_t size, uint64_t options, int fd = -1, bool dir_only = false) {
  uint32_t al[6];
  if (!copy_in(al, alist, sizeof al)) return Sys::fail(d::EFAULT_);
  if ((al[0] & 0xffffu) != 5 || ((options & 0x8) && !(al[1] & 0x80000000u)))
    return Sys::fail(d::EINVAL_);
  return pack_getattrlist(host_path, guest_path, al, buf, size, options, fd, dir_only);
}

int xattr_name(const char* darwin_name, char* out, size_t cap) {
  // Tuxintosh: private metadata is never a copyable guest xattr.
  if (d::g_macos_ssv && !strncmp(darwin_name, "idroid.", 7)) return d::ENOATTR_;
  int n = snprintf(out, cap, "user.%s", darwin_name);
  return n > 0 && static_cast<size_t>(n) < cap ? 0 : d::ENAMETOOLONG_;
}

// Tuxintosh: document tracking from iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6 (GPL-3.0-or-later).
// Darwin bsd/sys/fsctl.h, FSIOC_CAS_BSDFLAGS (_IOWR('A', 20, ...)).
// Foundation atomically sets UF_TRACKED this way before saving a version.
constexpr uint32_t kCasBsdFlags = 0xc00c4114;
struct CasBsdFlags { uint32_t expected, desired, actual; };

Sys change_flags(int held, uint64_t arg, bool cas) {
  if (d::is_macos_sealed_fd(held)) return Sys::fail(d::EROFS_);
  struct stat st;
  if (fstat(held, &st) != 0) return Sys::fail(d::err(errno));
  char file[32];
  snprintf(file, sizeof file, "/proc/self/fd/%d", held);
  CasBsdFlags flags{};
  if (cas) {
    if (!copy_in(&flags, arg, sizeof flags)) return Sys::fail(d::EFAULT_);
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return Sys::fail(d::ENOTSUP_);
    d::apply_guest_mode(st, file, -1, true, true, false);
  } else {
    flags.desired = static_cast<uint32_t>(arg);
  }
  if (d::g_macos_ssv && (flags.desired & d::UF_TRACKED_) && !document_volume_fd(held))
    return Sys::fail(d::ENOTSUP_);  // Tuxintosh: no private IDs on exports.
  {
    AttrHold hold(st);
    int e = cas ? d::compare_guest_flags(file, proc::cred().euid, st.st_uid,
                                         flags.expected, flags.desired, &flags.actual)
                : d::set_guest_flags(file, -1, flags.desired);
    if (e) return Sys::fail(e);
  }
  // Report the previous flags on both a match and a mismatch.
  if (cas && !copy_out(arg, &flags, sizeof flags)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// ---- setattrlist ------------------------------------------------------------------------

// The attributes that can be set, the rest being read-only (XNU bsd/sys/attr.h:
// ATTR_CMN_SETMASK, ATTR_CMN_VOLSETMASK for a volume, ATTR_VOL_SETMASK, ATTR_FILE_SETMASK;
// a directory and a fork have none), the largest buffer taken (ATTR_MAX_BUFFER), and the
// options (FSOPT_*).
constexpr uint32_t kCmnSet = 0x51C7FF00u, kCmnVolSet = 0x00006700u, kVolSet = 0x80002000u, kFileSet = 0x20u;
constexpr uint64_t kAttrMaxBuffer = 8192;

// Apple's cp -p uses FSOPT_RESOLVE_BENEATH when restoring tree timestamps.
// Pin the target with the host's scoped walk. Require the guest's volume and
// symlink mapping to agree before authorizing changes to that descriptor.
int pin_beneath(int dirfd, const char* name, int flags, bool no_links, int* held) {
  if (*name == '/') return d::EXDEV_;
  char mapped[path::kMax];
  int base;
  if (dirfd == d::AT_FDCWD_) {
    if (int e = path::resolve(".", true, mapped)) return e;
    base = open(mapped, O_DIRECTORY | O_PATH | O_CLOEXEC);
  } else {
    base = fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
  }
  if (base < 0) return d::err(errno);
  struct open_how how{};
  how.flags = flags;
  how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | (no_links ? RESOLVE_NO_SYMLINKS : 0);
  int fd = static_cast<int>(syscall(SYS_openat2, base, name, &how, sizeof how));
  int e = 0;
  if (fd < 0) {
    e = errno == ENOSYS ? d::ENOTSUP_ : d::err(errno);
  } else {
    e = at_path(base, name, !(flags & O_NOFOLLOW), mapped, nullptr, no_links);
    if (!e) {
      struct stat scoped{}, guest{};
      if (fstat(fd, &scoped) || fstatat(AT_FDCWD, mapped, &guest, flags & O_NOFOLLOW ? AT_SYMLINK_NOFOLLOW : 0))
        e = d::err(errno);
      else if (scoped.st_dev != guest.st_dev || scoped.st_ino != guest.st_ino)
        e = d::EXDEV_;
      else if (d::is_macos_sealed_host_path(mapped) || d::is_macos_sealed_fd(fd))
        e = d::EROFS_;
    }
    if (e) close(fd);
    else *held = fd;
  }
  close(base);
  return e;
}

// setattrlist, fsetattrlist and setattrlistat, in the order of XNU's setattrlist_internal:
// the file is found first, then the list is validated and the buffer unpacked, the caller
// is authorized for all of it (vnode_authattr's rules), and only then is anything changed.
//
// The file comes as `held`, a descriptor of the file itself that the caller took once and
// nobody else has: of a path's file one opened with O_PATH, of a descriptor's a duplicate.
// The file is read, authorized and changed through /proc/self/fd/N, so that neither a name
// given to another file meanwhile nor a descriptor closed and opened again by another
// thread can have that file changed with the permission of this one. (A descriptor of a
// link, which is what O_SYMLINK opens, is the link: nothing here follows, and what Linux
// refuses such a descriptor directly it does through its name.)
//
// Kept: owner, group, mode, flags, guest ACL, access time and modification time.
// The other attributes that can be set (creation, change and backup time, Finder info, an
// object UUID, protection class, ...) have no place on the host: they are validated, unpacked
// and dropped, which is what XNU's vnode_setattr does on a file system that has none.
Sys do_setattrlist(int held, uint64_t alist, uint64_t buf, uint64_t size, uint64_t options) {
  char host_path[32];
  snprintf(host_path, sizeof host_path, "/proc/self/fd/%d", held);
  const int fd = -1;         // the helpers take the name
  const bool follow = true;  // of host_path, which is the file itself
  struct stat st;
  if (fstat(held, &st) != 0) return Sys::fail(d::err(errno));

  uint32_t al[6];  // bitmapcount|reserved, common, vol, dir, file, fork
  if (!copy_in(al, alist, sizeof al)) return Sys::fail(d::EFAULT_);
  if ((al[0] & 0xffffu) != 5) return Sys::fail(d::EINVAL_);
  const uint32_t common = al[1], vol = al[2], dir = al[3], file = al[4], fork = al[5];
  if (vol ? (vol & ~kVolSet) || (common & ~kCmnVolSet) || file || fork
          : (common & ~kCmnSet) || dir || (file & ~kFileSet) || fork)
    return Sys::fail(d::EINVAL_);
  if (!common && !(vol & ~0x80000000u /*ATTR_VOL_INFO*/) && !dir && !file && !fork) return Sys::ok();
  if (size > kAttrMaxBuffer) return Sys::fail(d::ENOMEM_);
  uint8_t data[kAttrMaxBuffer];
  if (size && !copy_in(data, buf, size)) return Sys::fail(d::EFAULT_);

  // Unpack: the attributes in the order of their bits, each rounded up to 4 bytes.
  uint64_t off = 0;
  bool has_times = false, has_uid = false, has_gid = false, has_mode = false, has_flags = false;
  bool mode_given = false, owner_given = false;
  const uint8_t* acl = nullptr;
  size_t acl_len = 0;
  struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};  // access, modification
  uint32_t new_uid = 0, new_gid = 0, new_mode = 0, new_flags = 0, dropped = 0;
  for (int b = 0; b < 31; ++b) {
    if (!(common & (1u << b))) continue;
    uint32_t sz = (cmn_size(b) + 3) & ~3u;
    if (off + sz > size) return Sys::fail(d::EINVAL_);
    const uint8_t* p = data + off;
    off += sz;
    auto read_time = [&](struct timespec& out) {
      // Nanoseconds out of range are not refused: XNU carries them into the seconds
      // (tests/abi/setattrlist.c). Linux would refuse them, and gives two of them a
      // meaning of its own (UTIME_NOW, UTIME_OMIT), so they are carried here.
      int64_t v[2];
      memcpy(v, p, 16);
      int64_t carry = v[1] / 1000000000, nsec = v[1] % 1000000000, sec;
      if (nsec < 0) { nsec += 1000000000; --carry; }
      // Seconds the carry would take out of range stay where they are.
      if (__builtin_add_overflow(v[0], carry, &sec)) { sec = v[0]; nsec = carry > 0 ? 999999999 : 0; }
      out = {static_cast<time_t>(sec), static_cast<long>(nsec)};
    };
    switch (1u << b) {
      case 0x400:  // ATTR_CMN_MODTIME
        read_time(ts[1]);
        has_times = true;
        break;
      case 0x1000:  // ATTR_CMN_ACCTIME
        read_time(ts[0]);
        has_times = true;
        break;
      case 0x200: case 0x800: case 0x2000: case 0x10000000:  // CRTIME, CHGTIME, BKUPTIME, ADDEDTIME
        has_times = true;
        dropped |= 1u << b;
        break;
      case 0x8000: memcpy(&new_uid, p, 4); has_uid = owner_given = true; break;     // ATTR_CMN_OWNERID
      case 0x10000: memcpy(&new_gid, p, 4); has_gid = owner_given = true; break;    // ATTR_CMN_GRPID
      case 0x20000: memcpy(&new_mode, p, 4); has_mode = mode_given = true; break;  // ATTR_CMN_ACCESSMASK
      case 0x40000: memcpy(&new_flags, p, 4); has_flags = true; break;  // ATTR_CMN_FLAGS
      case 0x400000: {  // ATTR_CMN_EXTENDED_SECURITY
        // Take only one immutable snapshot of the guest's reference and payload.
        int32_t delta;
        uint32_t length;
        memcpy(&delta, p, 4);
        memcpy(&length, p + 4, 4);
        if (delta < 8 || length < filesec::header) return Sys::fail(d::EINVAL_);
        const size_t start = static_cast<size_t>(p - data) + delta;
        if (start > size || length > size - start) return Sys::fail(d::EINVAL_);
        acl = data + start;
        bool remove;
        if (filesec::required(acl, remove) != length) return Sys::fail(d::EINVAL_);
        acl_len = remove ? 0 : length;
        break;
      }
      default: dropped |= 1u << b; break;
    }
  }
  if (acl && acl < data + off) return Sys::fail(d::EINVAL_);
  if (vol & 0x2000u /*ATTR_VOL_NAME*/) {
    if (off + 8 > size) return Sys::fail(d::EINVAL_);
    ILOG(kMissing, "setattrlist: a volume's name is not kept");
    return Sys::fail(d::ENOTSUP_);
  }
  if (file & kFileSet) return Sys::fail(d::EINVAL_);  // ATTR_FILE_DEVTYPE: XNU refuses it as well
  if (dropped) ILOG(kMissing, "setattrlist: common attributes %#x are not kept", dropped);

  // Tuxintosh: serialize flag comparison with CAS, chflags and safe saves.
  AttrHold hold(st);
  if (has_flags && (new_flags & d::UF_TRACKED_) && d::g_macos_ssv && !document_volume_fd(held))
    return Sys::fail(d::ENOTSUP_);
  // Authorize, against the file as it is. A symbolic link's owner and flags cannot be
  // recorded on the host (darwin.h set_owner), so a link counts as the caller's and keeps
  // neither.
  const proc::Cred& cr = proc::cred();
  d::apply_guest_mode(st, host_path, fd, follow);
  const bool is_link = S_ISLNK(st.st_mode);
  const bool root = cr.euid == 0;
  const bool owner = root || is_link || st.st_uid == cr.euid;
  // Any time for the owner; for the others only the current one (utimes(NULL), which
  // libsystem marks with FSOPT_UTIMES_NULL), and only on a file they may write.
  // Tuxintosh: check the same guest groups and mode as access(2).
  if (has_times && !owner && (!(options & kFsoptUtimesNull) ||
      !(d::guest_access_bits(st, host_path, fd, cr.euid, cr.egid) & W_OK)))
    return Sys::fail(d::EACCES_);
  new_mode &= 07777u;
  if (has_mode && new_mode == (st.st_mode & 07777u)) has_mode = false;
  if (has_mode && !owner) return Sys::fail(d::EACCES_);  // not EPERM: tests/abi/setattrlist.c
  if (acl && !owner) return Sys::fail(d::EPERM_);
  if (is_link) has_flags = false;
  const uint32_t old_flags = is_link ? 0 : d::get_guest_flags(host_path, fd, follow);
  if (has_flags) {
    if (new_flags == old_flags) has_flags = false;
    // The upper half (SF_*) is the superuser's.
    else if (!owner || (!root && ((new_flags ^ old_flags) & 0xffff0000u))) return Sys::fail(d::EPERM_);
  }
  // The owner is the superuser's to change; the group the owner's, to one of its own.
  if (has_uid && new_uid == st.st_uid) has_uid = false;
  if (has_gid && new_gid == st.st_gid) has_gid = false;
  if (has_uid && !root) return Sys::fail(d::EPERM_);
  if (has_gid && !root && (!owner || new_gid != cr.egid)) return Sys::fail(d::EPERM_);
  // The set-id bits (vnode_authattr): only the superuser makes a file set-user-id for
  // another user, or set-group-id for a group the caller is not in; and an owner or a
  // group in the request, the one the file has or another, takes both bits away, unless
  // the same call gives the mode.
  if (has_mode && !root &&
      (((new_mode & S_ISUID) && (has_uid ? new_uid : st.st_uid) != cr.euid) ||
       ((new_mode & S_ISGID) && (has_gid ? new_gid : st.st_gid) != cr.egid)))
    return Sys::fail(d::EPERM_);
  if (owner_given && !mode_given && (st.st_mode & (S_ISUID | S_ISGID)) && !is_link) {
    new_mode = st.st_mode & 07777u & ~static_cast<uint32_t>(S_ISUID | S_ISGID);
    has_mode = true;
  }
  // A file that is immutable or append-only (UF_IMMUTABLE, UF_APPEND, SF_IMMUTABLE,
  // SF_APPEND) has nothing else changed, the superuser's or not, except by the call that
  // changes one of those flags. The host knows nothing of them: they are checked here.
  constexpr uint32_t kNoChange = 0x2u | 0x4u | 0x20000u | 0x40000u;
  if ((old_flags & kNoChange) && !(has_flags && ((new_flags ^ old_flags) & kNoChange)) &&
      (has_times || has_mode || has_uid || has_gid || has_flags || acl))
    return Sys::fail(d::EPERM_);

  filesec::Update update;
  if (acl) {
    if (int e = update.apply(held, acl, acl_len, has_uid || has_gid || has_mode || has_flags || has_times))
      return Sys::fail(e);
  }
  if ((has_uid || has_gid) && !is_link) {
    if (int e = d::set_owner(host_path, fd, has_uid ? new_uid : st.st_uid, has_gid ? new_gid : st.st_gid, follow))
      return Sys::fail(e);
  }
  if (has_mode) {
    if (int e = d::set_guest_mode(host_path, fd, new_mode, follow)) return Sys::fail(e);
  }
  if (has_flags) {
    if (int e = d::set_guest_flags(host_path, fd, new_flags, follow)) return Sys::fail(e);
  }
  if (ts[0].tv_nsec != UTIME_OMIT || ts[1].tv_nsec != UTIME_OMIT) {
    if (utimensat(AT_FDCWD, host_path, ts, 0) != 0) return Sys::fail(d::err(errno));
  }
  update.commit();
  return Sys::ok();
}

}  // namespace

// Tuxintosh: never attach private metadata to a Linux export, a mounted
// image, or a sealed file. O_PATH and event-only handles work through
// /proc/self/fd. A link itself is never followed via that spelling.
namespace filesec {
static bool eligible(int fd) {
  struct stat st{};
  return d::g_macos_ssv && !fstat(fd,&st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
         !path::is_linux_dev(st.st_dev) && document_volume_fd(fd);
}
int save(int held, const uint8_t* value, size_t len) {
  if (held < 0) return d::EBADF_;
  if (d::is_macos_sealed_fd(held)) return d::EROFS_;
  if (!eligible(held)) return len ? d::ENOTSUP_ : 0;
  char name[32];
  snprintf(name,sizeof name,"/proc/self/fd/%d",held);
  if (!len) {
    if (!removexattr(name,key) || errno == ENODATA || errno == ENOTSUP) return 0;
    return d::err(errno);
  }
  bool remove;
  if (!value || len < header || required(value,remove) != len || remove) return d::EINVAL_;
  return setxattr(name,key,value,len,0) ? d::err(errno) : 0;
}
int read(const char* file, int fd, bool follow, Value& value) {
  if (!d::g_macos_ssv) return 0;
  int held = fd < 0 ? open(file,O_PATH|O_CLOEXEC|(follow ? 0 : O_NOFOLLOW))
                    : fcntl(fd,F_DUPFD_CLOEXEC,0);
  if (held < 0) return d::err(errno);
  if (!eligible(held)) { close(held); return 0; }
  char name[32];
  snprintf(name,sizeof name,"/proc/self/fd/%d",held);
  // A single xattr read snapshots even a concurrently replaced record.
  // Keep this buffer in the cold path, off fs_call's own stack.
  uint8_t bytes[maximum];
  ssize_t got = getxattr(name,key,bytes,sizeof bytes);
  int error = errno;
  close(held);
  if (got < 0) return error == ENODATA || error == ENOTSUP ? 0 : d::err(error);
  bool remove;
  if (got < static_cast<ssize_t>(header) ||
      required(bytes,remove) != static_cast<size_t>(got) || remove) return d::EIO_;
  value.data.assign(bytes,bytes+got);
  return 0;
}
int copy(const char* src, const char* dst) {
  Value v;
  if (int e = read(src,-1,false,v)) return e;
  if (v.data.empty()) return 0;
  int fd = open(dst,O_PATH|O_CLOEXEC|O_NOFOLLOW);
  if (fd < 0) return d::err(errno);
  int e = save(fd,v.data.data(),v.data.size());
  close(fd);
  return e;
}
Sys report(int fd, uint64_t address, uint64_t size) {
  if (!size) return Sys::ok();
  uint64_t cap = 0;
  if (!copy_in(&cap,size,sizeof cap)) return Sys::fail(d::EFAULT_);
  Value v;
  if (fd >= 0) { if (int e = read(nullptr,fd,true,v)) return Sys::fail(e); }
  uint64_t n = v.data.size();
  if (address && n && cap >= n && !copy_out(address,v.data.data(),n)) return Sys::fail(d::EFAULT_);
  return copy_out(size,&n,sizeof n) ? Sys::ok() : Sys::fail(d::EFAULT_);
}
} // namespace filesec

// The cache above, for the calls that learn of a file without asking for its attributes:
// a directory read returns the inodes of a whole folder, and openbyid_np is what asks for
// one of them by number afterwards (Foundation replaces a file in place that way, and the
// Files app's zip of a folder is written that way).
void note_inode_path(int32_t fsid, uint64_t ino, const char* guest_path, bool listed) {
  record_inode_path(fsid, ino, guest_path, listed);
}

// A last resort for fsgetpath: walk the volume's tree for the inode. The file it is asked
// about is nearly always one an app is working in, so the walk starts at the containers and
// the user's own folder rather than at the root of a volume that holds the whole system -
// and it stops at a depth: a path that is deeper than this is not one a caller is naming.
const char* mount_point(int32_t fsid, char* buf);

namespace {
// Tuxintosh: a private file reference can survive a full guest restart.
// Search only the provisioned user's normal document locations on a cold
// miss. Keep each scan bounded and never follow a link into a shared tree.
#ifdef __x86_64__
struct ScanBudget {
  unsigned remaining = 4096;
  unsigned here = 0;
  uint64_t deadline = now() + 20000000ull;
  static uint64_t now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + t.tv_nsec;
  }
  bool available() const { return remaining && here && now() < deadline; }
};

bool searchable(int fd, const struct stat& st, int need) {
  const auto& cr = proc::cred();
  return !tuxintosh::vfs::authorize(nullptr, fd, st, need, cr.euid, cr.egid);
}

// Open each component relative to an already pinned directory. Guest
// search permission and enumeration permission are separate checks.
int pin_guest_dir(const char* name, int32_t fsid) {
  if (!name || name[0] != '/') return -1;
  int fd = open(path::root(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return -1;
  const char* part = name + 1;
  while (*part) {
    struct stat st;
    size_t len = strcspn(part, "/");
    if (!len || len > NAME_MAX || (len == 1 && part[0] == '.') ||
        (len == 2 && !strncmp(part, "..", 2)) || fstat(fd, &st) || !searchable(fd, st, X_OK)) {
      close(fd);
      return -1;
    }
    char entry[NAME_MAX + 1];
    memcpy(entry, part, len);
    entry[len] = 0;
    int child = openat(fd, entry, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    close(fd);
    if (child < 0) return -1;
    fd = child;
    part += len;
    if (*part) ++part;
  }
  if (volume_dev(fd) == fsid) return fd;
  close(fd);
  return -1;
}

bool valid_mac_hint(const char* guest, int32_t fsid, uint64_t ino) {
  char host[path::kMax], back[path::kMax];
  struct stat st;
  if (path::resolve(guest, false, host, nullptr, nullptr, true) || (path::in_share(host) && !path::in_linux(host)) ||
      !path::to_guest(host, back) || strcmp(guest, back) || volume_dev(host) != fsid ||
      lstat(host, &st) || tuxintosh::macdata::object_id(st) != ino) return false;
  if (proc::cred().euid && (!strncmp(guest, "/Users/", 7) || !strncmp(guest, "/private/", 9))) {
    char* last = strrchr(back, '/');
    if (!last) return false;
    *last = 0;
    int parent = pin_guest_dir(back, fsid);
    if (parent < 0) return false;
    struct stat dir{}, file{};
    bool ok = !fstat(parent, &dir) && searchable(parent, dir, X_OK) &&
              !fstatat(parent, last + 1, &file, AT_SYMLINK_NOFOLLOW) &&
              file.st_dev == st.st_dev && file.st_ino == st.st_ino;
    close(parent);
    if (!ok) return false;
  }
  return true;
}

// Takes ownership of fd even on a miss. The descriptor and the path are
// compared again at the point of use. Enumeration does not evict hot hints.
bool scan_guest_dir(int fd, const char* dir, int32_t fsid, uint64_t ino, char* out,
                    size_t cap, unsigned depth, dev_t tree, ScanBudget& left) {
  struct stat parent;
  if (!left.available() || fstat(fd, &parent) || parent.st_dev != tree ||
      !searchable(fd, parent, R_OK | X_OK) || volume_dev(fd) != fsid) {
    close(fd);
    return false;
  }
  if (tuxintosh::macdata::object_id(parent) == ino && strlen(dir) < cap &&
      valid_mac_hint(dir, fsid, ino)) {
    strcpy(out, dir);
    close(fd);
    return true;
  }
  DIR* stream = fdopendir(fd);
  if (!stream) { close(fd); return false; }
  bool found = false;
  while (left.available()) {
    const dirent* de = readdir(stream);
    if (!de) break;
    --left.remaining;
    --left.here;
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    if (de->d_ino && de->d_ino != ino && de->d_type != DT_UNKNOWN && de->d_type != DT_DIR) continue;
    struct stat st;
    if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != tree ||
        !(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) continue;
    char name[path::kMax];
    int n = snprintf(name, sizeof name, "%s/%s", dir, de->d_name);
    if (n < 0 || static_cast<size_t>(n) >= sizeof name || static_cast<size_t>(n) >= cap) continue;
    if (tuxintosh::macdata::object_id(st) == ino && valid_mac_hint(name, fsid, ino)) {
      memcpy(out, name, n + 1);
      found = true;
      break;
    }
    if (!depth || !S_ISDIR(st.st_mode)) continue;
    int child = openat(fd, de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (child >= 0 && scan_guest_dir(child, name, fsid, ino, out, cap, depth - 1, tree, left)) {
      found = true;
      break;
    }
  }
  closedir(stream);
  return found;
}

bool recover_mac_document(int32_t fsid, uint64_t ino, char* out, size_t cap) {
  if (fsid != mount_of("/").fsid || ino <= 2 || !out || !cap) return false;
  ScanBudget left;
  // Tuxintosh: one total search budget, including the earlier private roots.
  for (const char* root : {"/private/tmp", "/private/var/tmp", "/Users/darwin/Documents",
                           "/Users/darwin/Desktop", "/Users/darwin/Downloads",
                           "/private/var/mobile", "/private/var/containers", "/private/var/db"}) {
    left.here = !strcmp(root, "/private/tmp") || !strcmp(root, "/private/var/tmp") ? 256 : 1024;
    if (!left.available()) break;
    char host[path::kMax], back[path::kMax];
    if (path::resolve(root, false, host, nullptr, nullptr, true) || path::in_share(host) ||
        !path::to_guest(host, back) || strcmp(root, back) || volume_dev(host) != fsid) continue;
    int fd = pin_guest_dir(root, fsid);
    if (fd < 0) continue;
    struct stat st;
    if (fstat(fd, &st)) { close(fd); continue; }
    if (scan_guest_dir(fd, root, fsid, ino, out, cap, 5, st.st_dev, left)) {
      remember_mac_inode(fsid, ino, out, false);
      return true;
    }
  }
  return false;
}
#endif

bool find_inode_at(const char* host_dir, const char* guest_dir, int32_t fsid, uint64_t ino,
                   char* out, size_t cap, int depth, int* budget) {
  if (depth > 8 || *budget <= 0) return false;
  // One volume's tree only: an object number names a file within the volume it was given for,
  // and the same number names another file on another volume. A mount met below a root is
  // another volume's, and neither what is found in it nor what is kept from it may be named
  // with this fsid.
  if (volume_dev(host_dir) != fsid) return false;
  DIR* d = opendir(host_dir);
  if (!d) return false;
  bool found = false;
  while (dirent* de = readdir(d)) {
    // The budget is what the walk may look at, and a folder is looked into for each of its
    // entries: taken once per folder it was counting folders, and a wide one went past it.
    if (--*budget <= 0) break;
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char h[path::kMax], g[path::kMax];
    if (snprintf(h, sizeof h, "%s/%s", host_dir, de->d_name) >= static_cast<int>(sizeof h) ||
        snprintf(g, sizeof g, "%s/%s", strcmp(guest_dir, "/") ? guest_dir : "", de->d_name) >= static_cast<int>(sizeof g))
      continue;
    struct stat st;
    if (lstat(h, &st) != 0) continue;
    if (!mac_hints) record_inode_path(fsid, st.st_ino, g);
    if (tuxintosh::macdata::object_id(st) == ino && volume_dev(h) == fsid &&
        strlen(g) < cap && !path::in_share(h)) {
#ifdef __x86_64__
      if (mac_hints && !valid_mac_hint(g, fsid, ino)) continue;
#endif
      if (mac_hints) record_inode_path(fsid, ino, g);
      snprintf(out, cap, "%s", g);
      found = true;
      break;
    }
    if (S_ISDIR(st.st_mode) && find_inode_at(h, g, fsid, ino, out, cap, depth + 1, budget)) {
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
}
}  // namespace

bool find_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap) {
  // A caller names the volume with the fsid it was given, and only that volume's tree is
  // searched: an answer from another volume is a path to a different file that happens to
  // carry the same number, which is worse than no answer at all. A number that names no mount
  // here names nothing to search - and cannot be one a caller was given, since every call that
  // answers with an fsid (stat's st_dev, getattrlist's ATTR_CMN_FSID, statfs's f_fsid) answers
  // with one of the mounts below.
  if (ino <= 2) return false;
  char volume[path::kMax];
  if (!mount_point(fsid, volume)) return false;
  if (images::image_id(fsid)) {
    char host[path::kMax];
    int budget = 4096;
    return !path::resolve(volume, true, host) && find_inode_at(host, volume, fsid, ino, out, cap, 0, &budget);
  }
#ifdef __x86_64__
  if (mac_hints && fsid == tuxintosh::macdata::kData) {
    // Only the guarded private document roots and /private trees below
    // are eligible. Verify the final device again in the caller.
    return find_inode_path(tuxintosh::macdata::kRoot, ino, out, cap) &&
           tuxintosh::macdata::joined(out) && valid_mac_hint(out, tuxintosh::macdata::kRoot, ino);
  }
  if (mac_hints) return recover_mac_document(fsid, ino, out, cap);
#endif
  // The places a caller's own files are: an app's containers, the user's folder. (Not
  // /System, whose files no one replaces.)
  static const char* const kRoots[] = {"/private/var/mobile", "/private/var/containers",
                                       "/private/var/db", "/private/var/tmp", "/private/tmp"};
  int budget = 4096;  // entries looked at, so that a miss is not a stall
  for (const char* r : kRoots) {
    char h[path::kMax];
    if (path::resolve(r, true, h) != 0) continue;
    if (find_inode_at(h, r, fsid, ino, out, cap, 0, &budget)) return true;
    if (budget <= 0) break;
  }
  return false;
}

// Returns true if n is one of the calls here, with its result in *out.
// The mount point of the volume with this fsid (nullptr: none).
const char* mount_point(int32_t fsid, char* buf) {
  if (d::g_macos_ssv && folded_id(fsid)) return folded_mount(fsid - kFoldedBase).on;
  if (images::image_id(fsid)) {
    buf[0] = 0;
    images::enumerate([&](const images::Volume& v) {
      if (v.fsid != fsid) return true;
      strcpy(buf, v.on);
      return false;
    });
    return buf[0] ? buf : nullptr;
  }
  int n_mounts = 0;
  const Mount* ms = active_mounts(&n_mounts);
  for (int i = 0; i < n_mounts; ++i)
    if (ms[i].fsid == fsid) return ms[i].on;
  return nullptr;
}

bool lookup_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap) {
  if (ino <= 2) return false;
#ifdef __x86_64__
  if (mac_hints) {
    if (recall_mac_inode(fsid, ino, out, cap)) return true;
    // Tuxintosh: the Data fsid can name only a verified firmlink, never all of /.
    return fsid == tuxintosh::macdata::kData &&
           recall_mac_inode(tuxintosh::macdata::kRoot, ino, out, cap, true);
  }
#endif
  uint64_t k = ino_key(fsid, ino);
  const InoCacheSlot& s = g_ino_cache[k % kInoCacheSize];
  uint32_t v1 = s.seq.load(std::memory_order_acquire);
  if ((v1 & 1) || s.key != k) return false;
  char tmp[sizeof(InoCacheSlot::path)];
  memcpy(tmp, s.path, sizeof tmp);
  std::atomic_thread_fence(std::memory_order_acquire);
  if (s.seq.load(std::memory_order_relaxed) != v1) return false;
  size_t len = strnlen(tmp, sizeof tmp - 1);
  if (len == 0 || len + 1 > cap) return false;
  memcpy(out, tmp, len + 1);
  return true;
}

int32_t volume_dev(const char* host_path) {
  // Tuxintosh: the shared folder is a part of the volume that it is in.
  if (char guest[path::kMax]; path::in_share(host_path) && path::to_guest(host_path, guest)) return mount_dev(guest);
  size_t rl = strlen(path::root());
  while (rl > 1 && path::root()[rl - 1] == '/') --rl;
  if (strncmp(host_path, path::root(), rl) == 0 && (host_path[rl] == '/' || !host_path[rl]))
    return mount_dev(host_path[rl] ? host_path + rl : "/");
  if (strncmp(host_path, "/dev", 4) == 0 && (host_path[4] == '/' || !host_path[4])) return mount_of("/dev").fsid;
  return -1;
}

int32_t volume_dev(int fd) {
  char proc[64], host_path[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host_path, sizeof host_path - 1);
  if (n <= 0) return -1;
  host_path[n] = 0;
  return volume_dev(host_path);
}

// Tuxintosh: initialize once before any Mac guest, including CLI boots.
void init_document_tracking() {
  if (!g_attr_stripes) g_attr_stripes = shm::make<AttrStripe>(kAttrStripes + kNameStripes);
  if (!g_attr_stripes) fatal("cannot allocate document locks");
#ifdef __x86_64__
  struct stat root_st{};
  if (stat(path::root(), &root_st)) fatal("cannot identify guest root device");
  tuxintosh::macdata::host_root_device = root_st.st_dev;
  if (!mac_hints) mac_hints = shm::make<SharedHints>();
  if (!mac_hints) fatal("cannot allocate Mac file reference hints");
#endif
}

// Path and descriptor forms share the same attribute namespace. Other
// volumes and file types keep their original syscall handling below.
static bool mac_xattr(int n, const uint64_t* a, Sys* out, char* hp) {
  int e;
  const bool byfd = n == B_fgetxattr || n == B_fsetxattr || n == B_fremovexattr || n == B_flistxattr;
  const bool list = n == B_listxattr || n == B_flistxattr;
  const bool remove = n == B_removexattr || n == B_fremovexattr;
  const bool set = n == B_setxattr || n == B_fsetxattr;
  const unsigned opts = a[list ? 3 : (remove ? 2 : 5)];
  char key[256], file[40];
  if (!list && (e = xattr_name(gstr(a[1]), key, sizeof key))) {
    *out = Sys::fail(e);
    return true;
  }
  if (byfd) {
    snprintf(file, sizeof file, "/proc/self/fd/%d", static_cast<int>(a[0]));
  } else if ((e = path::resolve(gstr(a[0]), !(opts & 1), hp))) {
    *out = Sys::fail(e);
    return true;
  }
  // An O_PATH pin survives a rename and cannot release POSIX locks.
  filesec::Pin held(open(byfd ? file : hp, O_PATH | O_CLOEXEC | (byfd ? 0 : O_NOFOLLOW)));
  struct stat st {};
  if (held.fd >= 0 && !fstat(held.fd, &st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
      !path::is_linux_dev(st.st_dev) && document_volume_fd(held.fd)) {
    if ((set || remove) && d::is_macos_sealed_fd(held.fd)) {
      *out = Sys::fail(d::EROFS_);
      return true;
    }
    snprintf(file, sizeof file, "/proc/self/fd/%d", held.fd);
    AttrHold lock(st);
    using archive_xattr::Op;
    *out = list ? archive_xattr::list(file, a[1], a[2])
                : archive_xattr::access(set      ? Op::Set
                                        : remove ? Op::Delete
                                                 : Op::Get,
                                        file, key, a[2], a[3], opts);
    return true;
  }
  return false;
}

bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out) {
  char hp[path::kMax], hp2[path::kMax], gpath[path::kMax];
  int e;
  if (n >= B_getxattr && n <= B_flistxattr && d::g_macos_ssv && mac_xattr(n, a, out, hp))
    return true;
  switch (n) {
    case B_statfs64: case B_fstatfs64: {
      if (n == B_statfs64) {
        if ((e = path::resolve(gstr(a[0]), true, hp, gpath))) { *out = Sys::fail(e); return true; }
      } else {
        if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
        if ((e = path::resolve(gpath, true, hp))) { *out = Sys::fail(e); return true; }
      }
      images::Volume image;  // Tuxintosh
      Mount m = backing_mount(gpath, hp, guest_mount(gpath, image));
      if (strcmp(m.on, "/") == 0 && d::is_macos_sealed_guest_path(gpath))
        m.flags |= 0x1u | 0x40000000u;  // MNT_RDONLY | MNT_SNAPSHOT
      fill_statfs(m, hp, gp<uint8_t>(a[1]));
      *out = Sys::ok();
      return true;
    }
    case B_getfsstat64: {
      int n_mounts = 0;
      const Mount* ms = active_mounts(&n_mounts);
      if (!a[0]) {
        if (d::g_macos_ssv)
          for (int i = 0; i < path::kFoldedCount; ++i)
            if (present_folded_tree(i, hp)) ++n_mounts;
        images::enumerate([&](const images::Volume&) { ++n_mounts; return true; });
        *out = Sys::ok(static_cast<uint64_t>(n_mounts)); return true;
      }
      int max = static_cast<int>(a[1] / 2168), k = 0;
      for (; k < n_mounts && k < max; ++k) {
        path::resolve(ms[k].on, true, hp);
        fill_statfs(ms[k], hp, gp<uint8_t>(a[0] + k * 2168ull));
      }
      if (d::g_macos_ssv)
        for (int i = 0; i < path::kFoldedCount && k < max; ++i)
          if (present_folded_tree(i, hp))
            fill_statfs(folded_mount(i), hp, gp<uint8_t>(a[0] + (k++) * 2168ull));
      if (k < max) images::enumerate([&](const images::Volume& v) {
        if (!path::resolve(v.on, true, hp))
          fill_statfs(image_mount(v), hp, gp<uint8_t>(a[0] + (k++) * 2168ull));
        return k < max;
      });
      *out = Sys::ok(static_cast<uint64_t>(k));
      return true;
    }
    // Intel mkdirx_np supplies the same kauth_filesec as fchmodx_np.
    // Darwin syscalls.master lists (path, uid, gid, mode, xsecurity).
    // Never advertise an ACL or explicit ownership we cannot preserve.
    case B_mkdir_extended: case B_mkfifo_extended: {
      // ArchiveService supplies the caller's UID and KAUTH_GID_NONE.
      // Accept an explicit creator without granting arbitrary chown.
      const auto cred = proc::cred();
      const auto uid = static_cast<uint32_t>(a[1]), gid = static_cast<uint32_t>(a[2]);
      if (n == B_mkfifo_extended && (a[4] || uid != proc::kAuthIdNone || gid != proc::kAuthIdNone)) {
        *out = Sys::fail(d::ENOTSUP_); return true;
      }
      if ((uid != proc::kAuthIdNone && uid != cred.euid) ||
          (gid != proc::kAuthIdNone && gid != cred.egid)) {
        *out = Sys::fail(d::EPERM_); return true;
      }
      char name[kDarwinPathMax];
      if ((e = copy_in_path(a[0], name)) || (e = path::resolve(name, false, hp))) {
        *out = Sys::fail(e); return true;
      }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      if (n == B_mkfifo_extended) {
        *out = host(mkfifo(hp, static_cast<mode_t>(a[3]) & 07777));
        return true;
      }
      filesec::Value acl;
      if ((e = acl.snapshot(a[4]))) { *out = Sys::fail(e); return true; }
      if (!acl.data.empty() && !document_volume(hp)) { *out = Sys::fail(d::ENOTSUP_); return true; }
      // mkdir applies the host umask. Retain the effective mode in the
      // guest record if the host owner needs extra directory access.
      if (mkdir(hp, static_cast<mode_t>(a[3]) & 0777) < 0) {
        *out = Sys::fail(d::err(errno)); return true;
      }
      if (acl.data.empty()) {
        struct stat st{};
        if (lstat(hp, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0700) != 0700)
          d::set_guest_mode(hp, -1, st.st_mode & 0777, false);
        d::set_owner(hp, -1, proc::cred().euid, proc::cred().egid, false, true);
      } else {
        filesec::Pin dir(open(hp, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat st{};
        char name[32];
        snprintf(name, sizeof name, "/proc/self/fd/%d", dir.fd);
        if (dir.fd < 0 || fstat(dir.fd, &st)) { *out = Sys::fail(d::err(errno)); return true; }
        e = 0;
        if ((st.st_mode & 0700) != 0700) e = d::set_guest_mode(name, -1, st.st_mode & 0777);
        if (!e) e = d::set_owner(name, -1, proc::cred().euid, proc::cred().egid, true, true);
        if (!e) e = filesec::save(dir.fd, acl.data.data(), acl.data.size());
        if (e) {
          struct stat named{};
          if (!lstat(hp, &named) && st.st_dev == named.st_dev && st.st_ino == named.st_ino) rmdir(hp);
          *out = Sys::fail(e);
          return true;
        }
      }
      *out = Sys::ok();
      return true;
    }
    case B_mkdir: case B_mkdirat: {
      bool isat = n == B_mkdirat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      uint32_t want = static_cast<uint32_t>(a[isat ? 2 : 1]) & 07777;
      if (mkdir(hp, path::in_linux(hp) ? (want & 0777) : (want | 0700)) != 0) { *out = Sys::fail(d::err(errno)); return true; }
      if (!path::in_linux(hp) && (want & 0700) != 0700) d::set_guest_mode(hp, -1, want);
      d::set_owner(hp, -1, proc::cred().euid, proc::cred().egid, true, true);
      *out = Sys::ok();
      return true;
    }
    case B_clonefileat: case B_fclonefileat: {
      // clonefileat(src_dirfd, src, dst_dirfd, dst, flags); fclonefileat(srcfd, dst_dirfd,
      // dst, flags). Flags: CLONE_NOFOLLOW 1, CLONE_NOOWNERCOPY 2, CLONE_ACL 4.
      bool byfd = n == B_fclonefileat;
      uint32_t fl = static_cast<uint32_t>(a[byfd ? 3 : 4]);
      if (byfd) {
        char g[path::kMax];
        if ((e = fd_guest_path(static_cast<int>(a[0]), g)) || (e = path::resolve(g, true, hp))) { *out = Sys::fail(e); return true; }
      } else if ((e = at(static_cast<int64_t>(a[0]), a[1], !(fl & 1), hp))) {
        *out = Sys::fail(e);
        return true;
      }
      if ((e = at(static_cast<int64_t>(a[byfd ? 1 : 2]), a[byfd ? 2 : 3], false, hp2))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      struct stat st;
      if (lstat(hp2, &st) == 0) { *out = Sys::fail(d::EEXIST_); return true; }
      if (path::in_linux(hp) || path::in_linux(hp2)) {
        *out = Sys::fail(path::in_linux(hp) != path::in_linux(hp2) ? d::EXDEV_ : d::ENOTSUP_);
        return true;
      }
      // Only root keeps the source's owners; anyone else owns the copy.
      e = clone_tree(hp, hp2, (fl & 2) || proc::cred().euid != 0, fl & 4);
      ILOG(kLoad, "clonefile %s -> %s flags %#x: %d", hp, hp2, fl, e);
      *out = e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_rmdir:
      if ((e = path::resolve(gstr(a[0]), false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      if (path::is_share_top(hp)) { *out = Sys::fail(d::EBUSY_); return true; }  // Tuxintosh: as a mount point
      ILOG(kLoad, "rmdir %s by pid %d", hp, proc::self_pid());
      *out = host(rmdir(hp));
      return true;
    case B_unlink: case B_unlinkat: {
      bool isat = n == B_unlinkat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      if (path::is_share_top(hp)) { *out = Sys::fail(d::EBUSY_); return true; }  // Tuxintosh: as a mount point
      // Tuxintosh: AT_REMOVEDIR_DATALESS (0x100, XNU bsd/sys/fcntl.h) removes a folder too, with
      // no download of its contents first. rm of macOS 26 uses it, so `rm -r` failed on each folder.
      bool rmd = isat && (a[2] & (d::AT_REMOVEDIR_ | 0x100));
      if (rmd) ILOG(kLoad, "rmdir %s by pid %d", hp, proc::self_pid());
      *out = rmd ? host(rmdir(hp)) : unlink_file(hp);  // Tuxintosh: settle a pending replacement.
      return true;
    }
    case B_rename: case B_renameat: case B_renameatx_np: {
      bool isat = n != B_rename;
      int64_t fd1 = isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, fd2 = isat ? static_cast<int64_t>(a[2]) : d::AT_FDCWD_;
      if ((e = at(fd1, a[isat ? 1 : 0], false, hp)) || (e = at(fd2, a[isat ? 3 : 1], false, hp2))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp) || d::is_macos_sealed_host_path(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      // Tuxintosh: the shared folder stays where it is, as a mount point does. A rename would
      // move the folder of the host into the root (into the Trash, for example).
      if (path::is_share_top(hp) || path::is_share_top(hp2)) { *out = Sys::fail(d::EBUSY_); return true; }
      uint32_t fl = n == B_renameatx_np ? static_cast<uint32_t>(a[4]) : 0;
      // RENAME_SWAP 0x2 / RENAME_EXCL 0x4 -> Linux RENAME_EXCHANGE / RENAME_NOREPLACE
      unsigned lf = (fl & 0x2 ? 2u : 0u) | (fl & 0x4 ? 1u : 0u);
      if (fl & ~0x6u) ILOG(kMissing, "renameatx_np flags %#x", fl);
      // Ordinary case-only renames resolve to the same spelling. Restore the
      // requested leaf while refusing to overwrite a concurrent arrival.
      if (!lf && !strcmp(hp, hp2) && folded_id(volume_dev(hp))) {
        if ((e = copy_in_path(a[isat ? 3 : 1], gpath))) { *out = Sys::fail(e); return true; }
        const char* leaf = strrchr(gpath, '/');
        leaf = leaf ? leaf + 1 : gpath;
        char* actual = strrchr(hp2, '/') + 1;
        if (strcmp(actual, leaf) && !strcasecmp(actual, leaf) && strlen(actual) == strlen(leaf)) {
          strcpy(actual, leaf);
          lf = 1u;
        }
      }
      *out = rename_files(hp, hp2, lf);  // Tuxintosh: preserve tracked identity on replacement.
      if (!out->err && mac_hints) {
        bool moved_dir = remember_moved(hp2);
        if ((lf & 2u) && remember_moved(hp)) moved_dir = true;
        if (moved_dir) remember_folder_move(hp, hp2, lf & 2u);
      }
      return true;
    }
    case B_symlink: case B_symlinkat: {
      uint64_t target = a[0], lp = n == B_symlink ? a[1] : a[2];
      int64_t fd = n == B_symlink ? d::AT_FDCWD_ : static_cast<int64_t>(a[1]);
      if ((e = at(fd, lp, false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      *out = host(symlink(gstr(target), hp));
      return true;
    }
    case B_link: case B_linkat: {
      bool isat = n == B_linkat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], true, hp)) ||
          (e = at(isat ? static_cast<int64_t>(a[2]) : d::AT_FDCWD_, a[isat ? 3 : 1], false, hp2))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EXDEV_); return true; }
      // Tuxintosh: a new hard link cannot appear mid-save. Finish any
      // interrupted transaction before making its name ambiguous.
      AttrHold names(hp, hp2);
      if (d::g_macos_ssv && !path::in_share(hp)) {
        int pin = open(hp, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (pin < 0) { *out = Sys::fail(d::err(errno)); return true; }
        struct stat st;
        int error = fstat(pin, &st) ? d::err(errno) : 0;
        if (!error && S_ISREG(st.st_mode)) {
          AttrHold hold(st);
          uint32_t original;
          error = d::read_guest_flags(nullptr, pin, true, &original, nullptr, true);
        }
        close(pin);
        if (error) { *out = Sys::fail(error); return true; }
      }
      if (link(hp, hp2) == 0) *out = Sys::ok();
      else {
        e = path::link_fallback(hp, hp2, errno);
        *out = e ? Sys::fail(d::err(e)) : Sys::ok();
      }
      return true;
    }
    case B_chmod_extended: case B_fchmod_extended: {
      // Darwin (path or fd, uid, gid, mode, filesec). Check every requested
      // change before touching the inode. A descriptor can outlive its name.
      const bool by_fd = n == B_fchmod_extended;
      if (!by_fd && (e = at(d::AT_FDCWD_, a[0], true, hp))) { *out = Sys::fail(e); return true; }
      filesec::Pin pin(by_fd ? fcntl(static_cast<int>(a[0]), F_DUPFD_CLOEXEC, 0)
                             : open(hp, O_PATH | O_CLOEXEC | O_NOFOLLOW));
      if (pin.fd < 0) { *out = Sys::fail(d::err(errno)); return true; }
      struct stat st{};
      if (fstat(pin.fd, &st)) { *out = Sys::fail(d::err(errno)); return true; }
      if (d::is_macos_sealed_fd(pin.fd)) { *out = Sys::fail(d::EROFS_); return true; }
      if (S_ISLNK(st.st_mode)) { *out = Sys::fail(d::ENOTSUP_); return true; }
      char file[32];
      snprintf(file, sizeof file, "/proc/self/fd/%d", pin.fd);
      constexpr int fd = -1;
      AttrHold hold(st);
      // NULL preserves, _FILESEC_REMOVE (1) removes. The Darwin sentinel
      // KAUTH_UID_NONE is -101, different from chown's -1.
      filesec::Value acl;
      if (a[4] > 1 && (e = acl.snapshot(a[4]))) { *out = Sys::fail(e); return true; }
      d::apply_guest_mode(st, file, fd, true);
      const uint32_t uid = static_cast<uint32_t>(a[1]), gid = static_cast<uint32_t>(a[2]);
      const uint32_t mode = static_cast<uint32_t>(a[3]);
      const auto cred = proc::cred();
      const uint32_t owner = uid == UINT32_MAX || uid == proc::kAuthIdNone ? st.st_uid : uid;
      const uint32_t group = gid == UINT32_MAX || gid == proc::kAuthIdNone ? st.st_gid : gid;
      if (cred.euid && (st.st_uid != cred.euid || owner != st.st_uid ||
                        (group != st.st_gid && group != cred.egid))) {
        *out = Sys::fail(d::EPERM_); return true;
      }
      const bool change_owner = owner != st.st_uid || group != st.st_gid;
      filesec::Update update;
      if (a[4]) {
        if (d::get_guest_flags(file, fd, true) & 0x60006u) { *out = Sys::fail(d::EPERM_); return true; }
        e = update.apply(pin.fd, acl.data.data(), acl.data.size(), change_owner || mode != UINT32_MAX);
        if (e) { *out = Sys::fail(e); return true; }
      }
      int r = change_owner ? d::set_owner(file, fd, owner, group, true) : 0;
      if (!r && mode != UINT32_MAX) {
        r = d::set_guest_mode(file, fd, mode);
        if (r && change_owner) d::set_owner(file, fd, st.st_uid, st.st_gid, true);
      }
      if (!r) update.commit();
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_chmod: case B_fchmodat: {
      bool isat = n == B_fchmodat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], true, hp))) { *out = Sys::fail(e); return true; }
      int r = d::set_guest_mode(hp, -1, static_cast<uint32_t>(a[isat ? 2 : 1]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_fchmod: {
      EventMetadata event;
      int fd = static_cast<int>(a[0]);
      if ((e = event.bind(fd))) { *out = Sys::fail(e); return true; }
      if (event.file()) {
        struct stat st;
        if (stat(event.file(), &st)) { *out = Sys::fail(d::err(errno)); return true; }
        d::apply_guest_mode(st, event.file(), -1, true, true, false);
        const auto who = proc::cred().euid;
        if (who && who != st.st_uid) { *out = Sys::fail(d::EPERM_); return true; }
        fd = -1;
      }
      int r = d::set_guest_mode(event.file(), fd, static_cast<uint32_t>(a[1]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_chown: case B_lchown: case B_fchown: case B_fchownat: {
      // (path|fd, uid, gid) / fchownat(dirfd, path, uid, gid, flag); -1 keeps a value
      struct stat st;
      bool follow = n != B_lchown && !(n == B_fchownat && (a[4] & 0x20 /*AT_SYMLINK_NOFOLLOW*/));
      int fd = n == B_fchown ? static_cast<int>(a[0]) : -1;
      EventMetadata event;
      if (n == B_fchown && (e = event.bind(fd))) { *out = Sys::fail(e); return true; }
      if (event.file()) {
        snprintf(hp, sizeof hp, "%s", event.file());
        fd = -1;
      } else if (fd < 0) {
        e = n == B_fchownat ? at(static_cast<int64_t>(a[0]), a[1], follow, hp) : path::resolve(gstr(a[0]), follow, hp);
        if (e) { *out = Sys::fail(e); return true; }
      }
      int r = fd >= 0 ? fstat(fd, &st) : follow ? stat(hp, &st) : lstat(hp, &st);
      if (r != 0) { *out = Sys::fail(d::err(errno)); return true; }
      d::apply_guest_mode(st, fd >= 0 ? nullptr : hp, fd, follow);
      int k = n == B_fchownat ? 2 : 1;
      uint32_t uid = static_cast<uint32_t>(a[k]), gid = static_cast<uint32_t>(a[k + 1]);
      if (proc::cred().euid != 0 && ((uid != 0xffffffffu && uid != st.st_uid) || st.st_uid != proc::cred().euid)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      if (event.file() && proc::cred().euid && gid != UINT32_MAX && gid != st.st_gid &&
          gid != proc::cred().egid) { *out = Sys::fail(d::EPERM_); return true; }
      int err_own = d::set_owner(fd >= 0 ? nullptr : hp, fd, uid == 0xffffffffu ? st.st_uid : uid,
                                 gid == 0xffffffffu ? st.st_gid : gid, follow);
      *out = err_own ? Sys::fail(err_own) : Sys::ok();
      return true;
    }
    // Tuxintosh: both file and descriptor requests pass through the
    // same compare-and-swap and per-inode serialization.
    case B_chflags: case B_fchflags: case B_fsctl: case B_ffsctl: {
      const bool ctl = n == B_fsctl || n == B_ffsctl;
      if (ctl && static_cast<uint32_t>(a[1]) != kCasBsdFlags) return false;
      int held;
      if (n == B_fchflags || n == B_ffsctl) {
        int original = static_cast<int>(a[0]);
        if (original < 0 || fcntl(original, F_GETFD) < 0) { *out = Sys::fail(d::EBADF_); return true; }
        char file[32];
        snprintf(file, sizeof file, "/proc/self/fd/%d", original);
        held = open(file, O_PATH | O_CLOEXEC);
        if (held < 0) { *out = Sys::fail(d::EBADF_); return true; }
      } else {
        char name[kDarwinPathMax];
        if ((e = copy_in_path(a[0], name))) { *out = Sys::fail(e); return true; }
        const bool no_links = ctl && (a[3] & kFsoptNoFollowAny);
        const bool dir_only = name[0] && name[strlen(name) - 1] == '/';
        const bool follow = dir_only || !ctl || !(a[3] & (kFsoptNoFollow | kFsoptNoFollowAny));
        if ((e = path::resolve(name, follow, hp, nullptr, nullptr, no_links))) { *out = Sys::fail(e); return true; }
        held = open(hp, O_PATH | O_CLOEXEC | O_NOFOLLOW | (dir_only ? O_DIRECTORY : 0));
        if (held < 0) { *out = Sys::fail(d::err(errno)); return true; }
      }
      *out = change_flags(held, a[ctl ? 2 : 1], ctl);
      close(held);
      return true;
    }
    case B_utimes: case B_futimes: {
      struct timeval tv[2], *tp = nullptr;
      if (a[1]) {
        // Darwin LP64 timeval ends with 4 bytes of unspecified padding.
        // Linux reads all 8 bytes of tv_usec, so copy only the actual field.
        struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
        static_assert(sizeof(DarwinTimeval) == 16);
        DarwinTimeval v[2];
        if (!copy_in(v, a[1], sizeof v)) { *out = Sys::fail(d::EFAULT_); return true; }
        for (int i = 0; i < 2; ++i) {
          if (v[i].usec < 0 || v[i].usec >= 1000000) { *out = Sys::fail(d::EINVAL_); return true; }
          tv[i] = {v[i].sec, v[i].usec};
        }
        tp = tv;
      }
      if (n == B_futimes) {
        if (d::is_macos_sealed_fd(static_cast<int>(a[0]))) { *out = Sys::fail(d::EROFS_); return true; }
        *out = host(futimes(static_cast<int>(a[0]), tp));
        return true;
      }
      if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      *out = host(utimes(hp, tp));
      return true;
    }
    case B_truncate:
      if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
#ifdef __x86_64__
      if (d::g_macos_ssv) {
        const auto& cr = proc::cred();
        e = tuxintosh::vfs::truncate_file(hp, static_cast<off_t>(a[1]), cr.euid, cr.egid);
        *out = e ? Sys::fail(e) : Sys::ok();
        return true;
      }
#endif
      *out = host(truncate(hp, static_cast<off_t>(a[1])));
      return true;
    case B_ftruncate:
      if (d::is_macos_sealed_fd(static_cast<int>(a[0]))) { *out = Sys::fail(d::EROFS_); return true; }
      if (is_log_file(static_cast<int>(a[0]))) {
        logf("ikernel: pid %d (%s) truncates the kernel log (fd %d): refused", proc::self_pid(), g_exe_path,
             static_cast<int>(a[0]));
        *out = Sys::ok();
        return true;
      }
      *out = host(ftruncate(static_cast<int>(a[0]), static_cast<off_t>(a[1])));
      return true;
    // Tuxintosh: as for aio_fsync with O_DSYNC, do a real data flush.
    case B_fdatasync:
      *out = host(fdatasync(static_cast<int>(a[0])));
      return true;
    // Same strategy as F_FULLFSYNC / F_BARRIERFSYNC in do_fcntl: keep SQLite and app
    // installs from stalling on host block-device flushes during boot.
    case B_fsync: case B_fsync_nocancel:
      *out = fcntl(static_cast<int>(a[0]), F_GETFD) < 0 ? Sys::fail(d::EBADF_) : Sys::ok();
      return true;
    case B_sync: *out = Sys::ok(); return true;
    case B_chdir:
      *out = (e = path::chdir(gstr(a[0]))) ? Sys::fail(e) : Sys::ok();
      return true;
    case B_fchdir:
      if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
      *out = (e = path::chdir(gpath)) ? Sys::fail(e) : Sys::ok();
      return true;
    // The calling thread's own working directory; fd -1 gives it the process's again.
    case B___pthread_chdir:
      *out = (e = path::chdir(gstr(a[0]), true)) ? Sys::fail(e) : Sys::ok();
      return true;
    case B___pthread_fchdir:
      if (static_cast<int>(a[0]) == -1) { path::thread_cwd_clear(); *out = Sys::ok(); return true; }
      if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
      *out = (e = path::chdir(gpath, true)) ? Sys::fail(e) : Sys::ok();
      return true;
    case B_pipe: {
      int fds[2];
      if (pipe(fds) != 0) { *out = Sys::fail(d::err(errno)); return true; }
      *out = Sys::ok(static_cast<uint64_t>(fds[0]), static_cast<uint64_t>(fds[1]));
      return true;
    }
    case B_pipe2: {
      // Darwin's pipe2(fildes, flags) passes flags in a[1] and returns the pair in x0/x1
      // just like pipe(2); libsystem_kernel stores them into fildes in user space.
      int flags = static_cast<int>(a[1]);
      if (flags & ~(d::O_NONBLOCK_ | d::O_CLOEXEC_ | d::O_CLOFORK_)) {
        *out = Sys::fail(d::EINVAL_);
        return true;
      }
      int lflags = ((flags & d::O_NONBLOCK_) ? O_NONBLOCK : 0) |
                   ((flags & d::O_CLOEXEC_) ? O_CLOEXEC : 0);
      int fds[2];
      if (pipe2(fds, lflags) != 0) { *out = Sys::fail(d::err(errno)); return true; }
      tuxintosh::cloexec::note(fds[0], flags & d::O_CLOEXEC_);  // Tuxintosh
      tuxintosh::cloexec::note(fds[1], flags & d::O_CLOEXEC_);
      *out = Sys::ok(static_cast<uint64_t>(fds[0]), static_cast<uint64_t>(fds[1]));
      return true;
    }
    case B_poll: case B_poll_nocancel: {
      // (struct pollfd*, nfds, timeout ms): the layout and the low event bits are Linux's.
      uint32_t nfds = static_cast<uint32_t>(a[1]);
      if (nfds > 4096) { *out = Sys::fail(d::EINVAL_); return true; }
      struct pollfd* gfds = gp<struct pollfd>(a[0]);
      std::vector<struct pollfd> fds(gfds, gfds + nfds);
      for (auto& f : fds) f.events = static_cast<short>((f.events & 0x3f) | ((f.events & 0xc0) ? POLLIN : 0));
      // Tuxintosh: never sleep past a queued signal on the way into poll.
      const int ms = static_cast<int>(a[2]);
      timespec delay{ms / 1000, (ms % 1000) * 1000000L};
      int r = guest_wait_fds(c.th, fds.data(), nfds, ms < 0 ? nullptr : &delay, 0);
      if (r < 0) { *out = Sys::fail(d::err(errno)); return true; }
      for (uint32_t i = 0; i < nfds; ++i) {
        short ev = fds[i].revents & 0x3f;
        if ((ev & POLLIN) && (gfds[i].events & 0x40)) ev |= 0x40;  // POLLRDNORM
        gfds[i].revents = ev;
      }
      *out = Sys::ok(static_cast<uint64_t>(r));
      return true;
    }
    case B_select: case B_select_nocancel: case B_pselect: case B_pselect_nocancel: {
      // (nd, fd_set* in, ou, ex, timeout): timeval for select, timespec (and a signal
      // mask) for pselect. The sets are bit arrays in both systems.
      int nd = static_cast<int>(a[0]);
      if (nd < 0 || nd > 4096) { *out = Sys::fail(d::EINVAL_); return true; }
      bool ps = n == B_pselect || n == B_pselect_nocancel;
      uint8_t* sets[3] = {a[1] ? gp<uint8_t>(a[1]) : nullptr, a[2] ? gp<uint8_t>(a[2]) : nullptr,
                          a[3] ? gp<uint8_t>(a[3]) : nullptr};
      static const short kEv[3] = {POLLIN, POLLOUT, POLLPRI};
      std::vector<struct pollfd> fds;
      for (int fd = 0; fd < nd; ++fd) {
        short ev = 0;
        for (int k = 0; k < 3; ++k)
          if (sets[k] && (sets[k][fd / 8] >> (fd % 8) & 1)) ev |= kEv[k];
        if (ev) fds.push_back({fd, ev, 0});
      }
      // Tuxintosh: Darwin timeval has a 32-bit microsecond field. pselect
      // takes a timespec and an optional temporary 32-bit signal mask.
      timespec delay{};
      if (a[4]) {
        memcpy(&delay.tv_sec, gp<uint8_t>(a[4]), 8);
        if (ps) memcpy(&delay.tv_nsec, gp<uint8_t>(a[4]) + 8, 8);
        else { int32_t us; memcpy(&us, gp<uint8_t>(a[4]) + 8, 4); delay.tv_nsec = long{us} * 1000; }
        if (delay.tv_sec < 0 || delay.tv_nsec < 0 || delay.tv_nsec >= 1000000000) {
          *out = Sys::fail(d::EINVAL_); return true;
        }
      }
      int r = guest_wait_fds(c.th, fds.data(), fds.size(), a[4] ? &delay : nullptr, ps ? a[5] : 0);
      if (r < 0) { *out = Sys::fail(d::err(errno)); return true; }
      for (int k = 0; k < 3; ++k)
        if (sets[k]) memset(sets[k], 0, (static_cast<size_t>(nd) + 31) / 32 * 4);
      int ready = 0;
      for (auto& f : fds) {
        if (f.revents & POLLNVAL) { *out = Sys::fail(d::EBADF_); return true; }
        for (int k = 0; k < 3; ++k) {
          // An error or hangup makes the descriptor readable and writable, as select reports it.
          short hit = k == 2 ? POLLPRI : static_cast<short>(kEv[k] | POLLERR | POLLHUP);
          if (sets[k] && (f.events & kEv[k]) && (f.revents & hit)) {
            sets[k][f.fd / 8] |= static_cast<uint8_t>(1u << (f.fd % 8));
            ++ready;
          }
        }
      }
      *out = Sys::ok(static_cast<uint64_t>(ready));
      return true;
    }
    case B_flock: *out = host(flock(static_cast<int>(a[0]), static_cast<int>(a[1]))); return true;
    case B_getdtablesize: *out = Sys::ok(1000); return true;
    case B_umask: *out = Sys::ok(umask(static_cast<mode_t>(a[0]))); return true;
    case B_mkfifoat: {  // Tuxintosh: Darwin sys/stat.h and mkfifo(2).
      const int fd = static_cast<int>(a[0]);
      char name[kDarwinPathMax];
      if ((e = copy_in_path(a[1], name))) { *out = Sys::fail(e); return true; }
      if (name[0] != '/' && fd != d::AT_FDCWD_) {
        struct stat st{};
        if (fstat(fd, &st) < 0) { *out = Sys::fail(d::err(errno)); return true; }
        if (!S_ISDIR(st.st_mode)) { *out = Sys::fail(d::ENOTDIR_); return true; }
      }
      if ((e = at_path(fd, name, false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      *out = host(mkfifo(hp, static_cast<mode_t>(a[2]) & 07777));
      return true;
    }
    case B_mkfifo:
      if ((e = path::resolve(gstr(a[0]), false, hp))) { *out = Sys::fail(e); return true; }
      if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      *out = host(mkfifo(hp, static_cast<mode_t>(a[1])));
      return true;
    case B_pathconf: case B_fpathconf: {
      // _PC_LINK_MAX 1, NAME_MAX 4, PATH_MAX 5, PIPE_BUF 6, CASE_SENSITIVE 11, ...
      static const int64_t kVals[] = {0, 32767, 255, 255, 255, 1024, 512, 1, 0, 0, 0, 1, 1, 64};
      int64_t name = static_cast<int64_t>(a[1]);
      if (d::g_macos_ssv && name == 11 /* _PC_CASE_SENSITIVE */) {
        if (n == B_fpathconf) e = fd_guest_path(static_cast<int>(a[0]), gpath);
        else if (!(e = copy_in_path(a[0], hp2))) e = path::resolve(hp2, true, hp, gpath);
        if (e) { *out = Sys::fail(e); return true; }
        *out = Sys::ok(path::folded_tree(gpath) < 0);
        return true;
      }
      // Tuxintosh: the transfer sizes, which XNU answers from the mount's statfs (its I/O size
      // and block size, as statfs64 above gives them). libarchive divides by the alignment:
      // tar -cj ended on a division by 0. Not specific to x86_64: a fix for iDroid too.
      if (name == 16 /* _PC_ALLOC_SIZE_MIN */ || name == 23 /* _PC_REC_XFER_ALIGN */) { *out = Sys::ok(4096); return true; }
      if (name >= 20 && name <= 22 /* _PC_REC_{INCR,MAX,MIN}_XFER_SIZE */) { *out = Sys::ok(1 << 20); return true; }
      *out = Sys::ok(name >= 0 && name < 14 ? static_cast<uint64_t>(kVals[name]) : 0);
      return true;
    }
    case B_getattrlist: case B_getattrlistat: case B_fgetattrlist: {
      if (n == B_fgetattrlist) {
        if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
        path::resolve(gpath, true, hp);
        *out = do_getattrlist(hp, gpath, a[1], a[2], a[3], a[4], static_cast<int>(a[0]));
        return true;
      }
      bool isat = n == B_getattrlistat;
      uint64_t opts = isat ? a[5] : a[4];
      const char* gpth = gstr(a[isat ? 1 : 0]);
      if (!gpth) { *out = Sys::fail(d::EFAULT_); return true; }
      size_t len = strlen(gpth);
      // A path that ends in a slash names a directory: a link there must be followed (and
      // fails with ELOOP under "/.nofollow/" or FSOPT_NOFOLLOW_ANY).
      const bool dir_only = len > 0 && gpth[len - 1] == '/';
      const bool follow = dir_only || !(opts & (kFsoptNoFollow | kFsoptNoFollowAny));
      const bool no_links = (opts & kFsoptNoFollowAny) != 0;
      if ((e = at_path(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, gpth, follow, hp,
                       gpath, no_links))) { *out = Sys::fail(e); return true; }
      *out = do_getattrlist(hp, gpath, a[isat ? 2 : 1], a[isat ? 3 : 2], a[isat ? 4 : 3], opts, -1, dir_only);
      return true;
    }
    case B_setattrlist: case B_setattrlistat: case B_fsetattrlist: {
      if (n == B_fsetattrlist) {
        int fd = static_cast<int>(a[0]);
        // The file as it is now, whatever becomes of the number meanwhile.
        int held = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (held < 0) { *out = Sys::fail(d::EBADF_); return true; }
        // Of a file: XNU refuses what is no vnode (a socket, a pipe, a kqueue) before it reads
        // the list. Those have no path on the host either: /proc names them "kind:[...]".
        char link[32], target[8];
        snprintf(link, sizeof link, "/proc/self/fd/%d", held);
        if (readlink(link, target, sizeof target) > 0 && target[0] != '/') *out = Sys::fail(d::EINVAL_);
        else if (d::is_macos_sealed_fd(held)) *out = Sys::fail(d::EROFS_);
        else *out = do_setattrlist(held, a[1], a[2], a[3], a[4]);
        close(held);
        return true;
      }
      bool isat = n == B_setattrlistat;
      int64_t dirfd = isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_;
      uint64_t opts = isat ? a[5] : a[4];
      char name[kDarwinPathMax];
      if ((e = copy_in_path(a[isat ? 1 : 0], name))) { *out = Sys::fail(e); return true; }
      // A path that ends in a slash names a directory: a link there is followed, and
      // anything else is ENOTDIR (the resolver drops the slash).
      size_t len = strlen(name);
      const bool dir_only = len > 0 && name[len - 1] == '/';
      bool follow = dir_only || !(opts & (kFsoptNoFollow | kFsoptNoFollowAny));
      // A relative path starts from a directory: a descriptor of anything else is ENOTDIR,
      // before ".." could make a sibling's name of the file's own.
      if (name[0] != '/' && static_cast<int32_t>(dirfd) != d::AT_FDCWD_) {
        struct stat ds;
        if (fstat(static_cast<int>(dirfd), &ds) != 0) { *out = Sys::fail(d::EBADF_); return true; }
        if (!S_ISDIR(ds.st_mode)) { *out = Sys::fail(d::ENOTDIR_); return true; }
      }
      // FSOPT_NOFOLLOW_ANY refuses a link anywhere in the path, not only in the last
      // component: the resolver answers ELOOP for one in the middle.
      const bool no_links = (opts & kFsoptNoFollowAny) != 0;
      const int flags = O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW) | (dir_only ? O_DIRECTORY : 0);
      int held;
      if (opts & kFsoptResolveBeneath) {
        if ((e = pin_beneath(static_cast<int>(dirfd), name, flags, no_links, &held))) {
          *out = Sys::fail(e);
          return true;
        }
      } else {
        if ((e = at_path(dirfd, name, follow, hp, nullptr, no_links))) { *out = Sys::fail(e); return true; }
        if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
        held = open(hp, flags);
        if (held < 0) { *out = Sys::fail(d::err(errno)); return true; }
      }
      *out = do_setattrlist(held, a[isat ? 2 : 1], a[isat ? 3 : 2], a[isat ? 4 : 3], opts);
      close(held);
      return true;
    }
    case B_shm_open: case B_shm_unlink: {
      // POSIX shared memory objects: files shared by every process through the host
      // file system.
      const char* nm = gstr(a[0]);
      char safe[256];
      size_t k = 0;
      for (const char* q = nm; *q && k < sizeof safe - 1; ++q) safe[k++] = *q == '/' ? '_' : *q;
      safe[k] = 0;
      // A host directory outside the guest root: the guest cannot list or clean it.
      const char* hdir = path::shm_dir();
      mkdir(hdir, 0777);
      // Tuxintosh: POSIX names must never alias Mach entries, IOSurfaces
      // or named semaphores in the same per-boot scratch directory.
      if (!k) { *out = Sys::fail(d::EINVAL_); return true; }
      if (k > 251 || nm[k]) { *out = Sys::fail(d::ENAMETOOLONG_); return true; }
      snprintf(hp, sizeof hp, "%s/shm-%s", hdir, safe);
      if (n == B_shm_unlink) { *out = host(unlink(hp)); return true; }
      *out = host(open(hp, d::open_flags_to_linux(static_cast<int>(a[1])) | O_CLOEXEC, static_cast<mode_t>(a[2])));
      if (!out->err) tuxintosh::cloexec::note(static_cast<int>(out->v0), a[1] & d::O_CLOEXEC_);  // Tuxintosh
      return true;
    }
    case B_sem_open: case B_sem_unlink: {
      // POSIX named semaphores: a counter in a file every process can map, kept beside
      // the shared memory objects (so they too last until the next boot). The guest's
      // sem_t* is the descriptor.
      const char* nm = gstr(a[0]);
      char safe[256];
      size_t k = 0;
      for (const char* q = nm; *q && k < sizeof safe - 1; ++q) safe[k++] = *q == '/' ? '_' : *q;
      safe[k] = 0;
      const char* hdir = path::shm_dir();
      mkdir(hdir, 0777);
      snprintf(hp, sizeof hp, "%s/sem-%s", hdir, safe);
      if (n == B_sem_unlink) { *out = host(unlink(hp)); return true; }
      int oflag = static_cast<int>(a[1]);
      int lf = O_RDWR | O_CLOEXEC;
      if (oflag & d::O_CREAT_) lf |= O_CREAT;
      if (oflag & d::O_EXCL_) lf |= O_EXCL;
      // Created under a private name and linked when its value is in place, so nobody
      // opens a semaphore without one.
      int fd = open(hp, O_RDWR | O_CLOEXEC);
      if (fd >= 0 && (lf & O_EXCL) && (lf & O_CREAT)) { close(fd); *out = Sys::fail(d::EEXIST_); return true; }
      if (fd < 0 && (lf & O_CREAT)) {
        char tmp[path::kMax + 32];
        snprintf(tmp, sizeof tmp, "%s.%d", hp, getpid());
        fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd >= 0) {
          uint32_t v = static_cast<uint32_t>(a[3]);
          bool ok = pwrite(fd, &v, 4, 0) == 4 && ftruncate(fd, 4096) == 0;
          // (Not link(): Android's policy forbids hard links here.)
          if (!ok || syscall(SYS_renameat2, AT_FDCWD, tmp, AT_FDCWD, hp, 1 /*RENAME_NOREPLACE*/) != 0) {
            close(fd);  // lost a race: the other one's is the semaphore
            unlink(tmp);
            fd = ok ? open(hp, O_RDWR | O_CLOEXEC) : -1;
          }
        }
      }
      *out = host(fd);
      return true;
    }
    case B_sem_close: *out = host(close(static_cast<int>(a[0]))); return true;
    case B_sem_wait: case B_sem_wait_nocancel: case B_sem_trywait: case B_sem_post: {
      void* m = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<int>(a[0]), 0);
      if (m == MAP_FAILED) { *out = Sys::fail(d::EINVAL_); return true; }
      auto* w = static_cast<std::atomic<uint32_t>*>(m);
      if (n == B_sem_post) {
        w->fetch_add(1);
        shm::wake_all(w);
        *out = Sys::ok();
      } else {
        while (true) {
          if (retiring_on_exec()) { *out = Sys::fail(d::EINTR_); break; }
          uint32_t v = w->load();
          if (v > 0) {
            if (w->compare_exchange_weak(v, v - 1)) { *out = Sys::ok(); break; }
          } else if (n == B_sem_trywait) {
            *out = Sys::fail(d::EAGAIN_);
            break;
          } else {
            shm::wait(w, 0, -1);
          }
        }
      }
      munmap(m, 4096);
      return true;
    }
    case B_getattrlistbulk: {
      // (dirfd, alist, buf, size, options): one packed record per entry, each starting
      // with its u32 length; the directory offset moves past the entries returned.
      int dfd = static_cast<int>(a[0]);
      char dir_guest[path::kMax];
      if ((e = fd_guest_path(dfd, dir_guest))) { *out = Sys::fail(e); return true; }
      if (a[4] & 0x40) {  // FSOPT_LIST_SNAPSHOT (fs_snapshot_list): volumes here have none
        *out = Sys::ok(0);
        return true;
      }
      // Tuxintosh: reject a malformed request even on an empty directory.
      // Validate before consuming a directory cookie. sys/attr.h defines
      // the valid bit sets for directories, files and extended attributes.
      uint32_t al[6];
      if (!copy_in(al, a[1], sizeof al)) { *out = Sys::fail(d::EFAULT_); return true; }
      const uint32_t fork_mask = (a[4] & 0x20) ? 0x1ffcu : 0x3u;
      if ((al[0] & 0xffffu) != 5 || (al[1] & kBulkRequired) != kBulkRequired || al[2] ||
          (al[3] & ~0x3fu) || (al[4] & ~0x37ffu) || (al[5] & ~fork_mask)) {
        *out = Sys::fail(d::EINVAL_);
        return true;
      }
      char dir_host[path::kMax];
      // Tuxintosh: use the same directory and extended-field layout on retry.
      if ((e = path::resolve(dir_guest, true, dir_host))) { *out = Sys::fail(e); return true; }
      constexpr uint64_t kReportFull = 0x4;
      constexpr uint64_t kBulkFlags = 0x8 | 0x20 | 0x200;  // sys/attr.h: PACK_INVAL_ATTRS, ATTR_CMN_EXTENDED, RETURN_REALDEV
      const uint64_t flags = kFsoptNoFollow | kReportFull | (a[4] & kBulkFlags);
      std::vector<uint8_t> large;
      uint64_t used = 0, count = 0;
      alignas(8) uint8_t dbuf[4096];
      while (true) {
        off_t pos = lseek(dfd, 0, SEEK_CUR);
        // Tuxintosh: do not fetch a batch if we cannot remember its start.
        if (pos < 0) { *out = Sys::fail(d::err(errno)); return true; }
        long nb = syscall(SYS_getdents64, dfd, dbuf, sizeof dbuf);
        // Tuxintosh: a descriptor that cannot be read (EBADF of an O_PATH one) is an error, as
        // on XNU, and not an empty folder.
        if (nb < 0 && count == 0) {
          *out = Sys::fail(d::err(errno));
          return true;
        }
        if (nb <= 0) break;
        // Tuxintosh: a directory entry belongs to the caller only after the
        // whole record fits. Keep the previous offset to retry a short read.
        int pending_error = 0;
        for (long i = 0; i < nb;) {
          auto* de = reinterpret_cast<struct dirent64*>(dbuf + i);
          i += de->d_reclen;
          if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) { pos = de->d_off; continue; }
          char ch[path::kMax], cg[path::kMax];
          int nh = snprintf(ch, sizeof ch, "%s/%s", dir_host, de->d_name);
          int ng = snprintf(cg, sizeof cg, "%s/%s", strcmp(dir_guest, "/") ? dir_guest : "", de->d_name);
          const bool too_long = nh < 0 || static_cast<size_t>(nh) >= sizeof ch ||
                                ng < 0 || static_cast<size_t>(ng) >= sizeof cg;
          const uint64_t left = a[3] - used;
          alignas(8) uint8_t scratch[8192];
          uint8_t* rec = scratch;
          uint32_t len = 0;
          auto pack = [&](size_t capacity) {
            Sys result = pack_getattrlist(ch, cg, al, reinterpret_cast<uint64_t>(rec), capacity, flags, -1, false, true);
            if (!result.err) memcpy(&len, rec, sizeof len);
            return result.err;
          };
          int error = too_long ? d::ENAMETOOLONG_ : pack(sizeof scratch);
          // Multiple long path references can exceed the fast scratch buffer.
          // Retry once with bounded storage. Never return a truncated record.
          if (!error && len > sizeof scratch && len <= left && len <= 5 * path::kMax) {
            large.resize((static_cast<size_t>(len) + 7) & ~size_t(7));
            rec = large.data();
            error = pack(large.size());
          }
          if (error == d::ENOENT_) { pos = de->d_off; continue; }
          if (error) {
            // Tuxintosh: give the caller a named error and keep later siblings
            // reachable. A caller that did not opt in can retry this exact item.
            if (!(al[1] & kEntryError)) { pending_error = error; break; }
            rec = scratch;
            len = bulk_error_record(rec, sizeof scratch, al, flags, de->d_name, de->d_type, error);
          }
          const uint64_t adv = (static_cast<uint64_t>(len) + 7) & ~7ull;
          if (len < 4 || adv > left || adv > (rec == scratch ? sizeof scratch : large.size())) {
            pending_error = d::ERANGE_;
            break;
          }
          memset(rec + len, 0, adv - len);
          uint32_t l32 = static_cast<uint32_t>(adv);
          memcpy(rec, &l32, sizeof l32);
          // Tuxintosh: a failed copy must not advance this entry's cookie.
          if (a[2] > UINT64_MAX - used || !copy_out(a[2] + used, rec, adv)) {
            pending_error = d::EFAULT_;
            break;
          }
          used += adv;
          ++count;
          pos = de->d_off;
        }
        if (pending_error) {
          // Tuxintosh: reporting a normal short read here would skip a
          // whole Linux batch if the cookie could not be restored.
          if (lseek(dfd, pos, SEEK_SET) < 0) { *out = Sys::fail(d::err(errno)); return true; }
          if (!count) { *out = Sys::fail(pending_error); return true; }
          break;
        }
      }
      *out = Sys::ok(count);
      return true;
    }
    case B_getxattr: case B_fgetxattr: {
      // (path|fd, name, value, size, position, options)
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      ssize_t r;
      if (n == B_fgetxattr) r = fgetxattr(static_cast<int>(a[0]), nm, gp<void>(a[2]), a[3]);
      else {
        if ((e = path::resolve(gstr(a[0]), !(a[5] & 1), hp))) { *out = Sys::fail(e); return true; }
        r = (a[5] & 1) ? lgetxattr(hp, nm, gp<void>(a[2]), a[3]) : getxattr(hp, nm, gp<void>(a[2]), a[3]);
      }
      if (r < 0 && (errno == ENODATA || errno == ENOTSUP || errno == EOPNOTSUPP)) { *out = Sys::fail(d::ENOATTR_); return true; }
      *out = host(r);
      return true;
    }
    case B_setxattr: case B_fsetxattr: {
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      int r;
      if (n == B_fsetxattr) {
        if (d::is_macos_sealed_fd(static_cast<int>(a[0]))) { *out = Sys::fail(d::EROFS_); return true; }
        r = fsetxattr(static_cast<int>(a[0]), nm, gp<void>(a[2]), a[3], 0);
      } else {
        if ((e = path::resolve(gstr(a[0]), !(a[5] & 1), hp))) { *out = Sys::fail(e); return true; }
        if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
        r = (a[5] & 1) ? lsetxattr(hp, nm, gp<void>(a[2]), a[3], 0)
                       : setxattr(hp, nm, gp<void>(a[2]), a[3], 0);
      }
      *out = (r < 0 && (errno == ENOTSUP || errno == EOPNOTSUPP)) ? Sys::ok() : host(r);
      return true;
    }
    case B_removexattr: case B_fremovexattr: {
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      int r;
      if (n == B_fremovexattr) {
        if (d::is_macos_sealed_fd(static_cast<int>(a[0]))) { *out = Sys::fail(d::EROFS_); return true; }
        r = fremovexattr(static_cast<int>(a[0]), nm);
      } else {
        // (path, name, options): XATTR_NOFOLLOW 0x1 asks for the link itself.
        if ((e = path::resolve(gstr(a[0]), !(a[2] & 1), hp))) { *out = Sys::fail(e); return true; }
        if (d::is_macos_sealed_host_path(hp)) { *out = Sys::fail(d::EROFS_); return true; }
        r = (a[2] & 1) ? lremovexattr(hp, nm) : removexattr(hp, nm);
      }
      if (r < 0 && (errno == ENODATA || errno == ENOTSUP || errno == EOPNOTSUPP)) { *out = Sys::fail(d::ENOATTR_); return true; }
      *out = host(r);
      return true;
    }
    case B_listxattr: case B_flistxattr: *out = Sys::ok(0); return true;
    case B_setsid: *out = proc::setsid(); return true;
    case B_getsid: *out = proc::getsid(static_cast<int32_t>(a[0])); return true;
    case B_setpgid: *out = proc::setpgid(static_cast<int32_t>(a[0]), static_cast<int32_t>(a[1])); return true;
    case B_getpgid: *out = proc::getpgid(static_cast<int32_t>(a[0])); return true;
    case B_getpgrp: *out = proc::getpgid(0); return true;
    case B_setuid: case B_seteuid: case B_setgid: case B_setegid:
    case B_setreuid: case B_setregid: {
      // XNU's rules: the superuser sets any id (setuid/setgid set all three); others
      // only switch between their real and saved ids.
      proc::Cred& cr = proc::cred();
      bool gid = n == B_setgid || n == B_setegid || n == B_setregid;
      uint32_t& r = gid ? cr.rgid : cr.ruid;
      uint32_t& e = gid ? cr.egid : cr.euid;
      uint32_t& sv = gid ? cr.svgid : cr.svuid;
      bool root = cr.euid == 0;
      auto allowed = [&](uint32_t v) { return root || v == r || v == sv; };
      uint32_t v = static_cast<uint32_t>(a[0]);
      if (n == B_setreuid || n == B_setregid) {
        uint32_t nr = static_cast<uint32_t>(a[0]), ne = static_cast<uint32_t>(a[1]);
        if ((nr != 0xffffffffu && !allowed(nr)) || (ne != 0xffffffffu && !allowed(ne))) {
          *out = Sys::fail(d::EPERM_);
          return true;
        }
        if (nr != 0xffffffffu) r = nr;
        if (ne != 0xffffffffu) e = ne;
        if (nr != 0xffffffffu || (ne != 0xffffffffu && ne != r)) sv = e;
      } else if (!allowed(v)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      } else if (n == B_seteuid || n == B_setegid) {
        e = v;
      } else if (root) {
        r = e = sv = v;
      } else {
        e = v;
      }
      ILOG(kTrap, "  cred uid %u/%u/%u gid %u/%u/%u", cr.ruid, cr.euid, cr.svuid, cr.rgid, cr.egid, cr.svgid);
      *out = Sys::ok();
      return true;
    }
    case B_settid: case B_settid_with_pid: {
      // pthread_setugid_np: the calling thread acts as another user until it goes back
      // (installd works as _installd this way). settid_with_pid takes the ids of a process.
      uint32_t uid = static_cast<uint32_t>(a[0]), gid = static_cast<uint32_t>(a[1]);
      if (n == B_settid_with_pid) {
        proc::Cred other;
        if (!a[1]) uid = gid = proc::kAuthIdNone;
        else if (!proc::cred_of_pid(static_cast<int32_t>(a[0]), &other)) { *out = Sys::fail(d::ESRCH_); return true; }
        else uid = other.euid, gid = other.egid;
      }
      int e = proc::assume_identity(uid, gid);
      ILOG(kTrap, "  thread cred uid %u gid %u: %d", proc::cred().euid, proc::cred().egid, e);
      *out = e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_setgroups: case B_initgroups: case B_setlogin:
      *out = Sys::ok();
      return true;
    case B_getgroups:
      if (a[0] && a[1]) { uint32_t g0 = proc::cred().egid; memcpy(gp<uint8_t>(a[1]), &g0, 4); }
      *out = Sys::ok(1);
      return true;
    case B_getlogin:
      if (a[0] && a[1] >= 5) memcpy(gp<char>(a[0]), "root", 5);
      *out = Sys::ok();
      return true;
    case B_getpriority: *out = Sys::ok(0); return true;
    case B_setpriority: *out = Sys::ok(); return true;
    case B_mount: case B_unmount: case B_fmount: case B_funmount:
      // Tuxintosh: never report success for an image that is still mounted.
      if (images::enabled && (n == B_unmount || n == B_funmount)) {
        const int fd = static_cast<int>(a[0]);
        int err;
        if (n == B_unmount) {
          // Tuxintosh: Darwin unmount resolves the mount point relative to
          // cwd and respects MNT_NOFOLLOW (sys/mount.h) for the whole walk.
          err = copy_in_path(a[0], hp2);
          if (!err) err = path::resolve(hp2, true, hp, gpath, nullptr, (a[1] & 0x08000000) != 0);
        } else {
          // A disconnected FUSE root can still pass fstat, while Linux now
          // names its descriptor "/" and fstatfs reports ENOTCONN.
          struct statfs fs;
          if (fstatfs(fd, &fs)) {
            *out = Sys::fail(d::err(errno == ENOTCONN ? ESTALE : errno));
            return true;
          }
          err = fd_guest_path(fd, gpath);
          if (!err && !strncmp(gpath, "/Volumes/", 9)) err = path::resolve(gpath, false, hp);
        }
        if (err) { *out = Sys::fail(err); return true; }
        if (!strncmp(gpath, "/Volumes/", 9)) {
          images::Volume image;
          // Capture the device token first. A concurrent replacement after
          // the identity check must never become the target of this request.
          const bool mounted = image.match(gpath) && !strcmp(gpath, image.on);
          struct stat current, held;
          if (lstat(hp, &current)) *out = Sys::fail(d::err(errno));
          else if (!mounted) *out = Sys::fail(d::EINVAL_);
          else if (n == B_funmount && (fstat(fd, &held) || held.st_dev != current.st_dev ||
                                       held.st_ino != current.st_ino)) *out = Sys::fail(d::err(ESTALE));
          else *out = images::eject(image, (a[1] & 0x80000) != 0) ? Sys::ok() : Sys::fail(d::EBUSY_);
          return true;
        }
      }
      if (n == B_mount || n == B_unmount)
        ILOG(kMissing, "%s %s: pretended", bsd_name(n), n == B_mount ? gstr(a[1]) : gstr(a[0]));
      else
        ILOG(kMissing, "%s fd %lld: pretended", bsd_name(n), (long long)a[n == B_fmount ? 1 : 0]);
      *out = Sys::ok();
      return true;
    default:
      return false;
  }
}

}  // namespace idroid::trap
