// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: the file system events of the guest.
//
// fseventsd reads the changes of the file system from the kernel and tells each program
// that watches a folder (the Finder for each folder that it shows). It opens
// /dev/fsevents, asks for an event stream with the ioctl FSEVENTS_CLONE and reads records
// from the stream. iDroid gives it a stream that never has a record, so no program learns
// of a change that another one made: a file from the host or from Terminal did not appear
// in the Finder.
//
// Here a stream has real records. The files of the guest are files of the host, so a thread
// watches folders of the root with inotify and writes one record for each change. That
// covers a change by a guest program and a change from the host (a file that the window
// copies into the guest). The folders are the home folders under /Users without their
// Library folders except for CloudStorage and Mobile Documents, the top of /Applications,
// /Volumes and /private/tmp, and the shared folder (path.h). A change in another place
// gives no record. Library itself is a sentinel only, never a directory to enumerate.
//
// The interface is that of XNU (bsd/sys/fsevents.h and bsd/vfs/vfs_fsevents.c, read for the
// numbers and the layout of a record; the code is new). A record of a stream:
//
//   int32 type        FSE_*; with FSEVENTS_WANT_EXTENDED_INFO, flags from bit 12
//   int32 pid         the process that made the change (0 here: not known)
//   arguments, each: uint16 kind, uint16 length, data
//     STRING path with its 0, DEV int32, INO uint64, MODE int32, UID uint32,
//     GID uint32 (XNU puts the document id there), or FINFO in their place for a stream
//     with FSEVENTS_WANT_COMPACT_EVENTS. A rename has these twice, the old place first.
//     INT64 the time of the event (mach_absolute_time)
//   uint16 FSE_ARG_DONE
//
// A stream is a pipe in packet mode: one write is one record, and one read gives one
// record whole.
#include "fsevents.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "commpage.h"
#include "log.h"
#include "mac_data.h"
#include "path.h"
#include "signals.h"
#include "vm.h"

namespace tuxintosh::fsevents {
namespace {
using namespace idroid;

enum : int32_t {
  kCreateFile = 0, kDelete = 1, kStatChanged = 2, kRename = 3, kContentModified = 4, kCreateDir = 7,
  kEventsDropped = 999,
};
enum : uint16_t {
  kArgString = 2, kArgInt64 = 5, kArgIno = 7, kArgUid = 8, kArgDev = 9, kArgMode = 10, kArgGid = 11,
  kArgFinfo = 12, kArgDone = 0xb33f,
};

struct Stream {
  int read_fd = -1, write_fd = -1;
  bool compact = false, extended = false, dropped = false;
  uint64_t newest = 0;  // the time of the newest record: FSEVENTS_GET_CURRENT_ID
};
constexpr int kStreams = 8;
Stream g_streams[kStreams];
std::mutex g_lock;
bool g_watching = false;
pthread_t g_thread;

int g_inotify = -1;
// The watcher thread owns the maps. Keep the existing budget for ordinary
// watches (including the Linux projection), independently of cloud folders.
struct Watch {
  std::string folder;
  dev_t device;
  ino_t inode;
  bool cloud;
};
std::map<int, Watch> g_watches;
size_t g_cloud_count = 0;
constexpr size_t kMostWatches = 4096, kMostCloudWatches = 1024;
// A large first provider must not crowd out the other root or its sentinel.
constexpr size_t kReservedRoots = 48;
constexpr int kCloudDepth = 12;
constexpr const char* kCloudRoots[] = {"CloudStorage", "Mobile Documents"};
constexpr uint32_t kMask = IN_CREATE | IN_DELETE | IN_CLOSE_WRITE | IN_ATTRIB | IN_MOVED_FROM | IN_MOVED_TO;

struct Record {
  uint8_t bytes[4096];
  size_t size = 0;
  bool fits = true;
  void put(const void* data, size_t n) {
    if (size + n > sizeof bytes) { fits = false; return; }
    memcpy(bytes + size, data, n);
    size += n;
  }
  template <typename T> void value(T v) { put(&v, sizeof v); }
  void arg(uint16_t kind, const void* data, size_t n) {
    value<uint16_t>(kind);
    value<uint16_t>(static_cast<uint16_t>(n));
    put(data, n);
  }
};

// What a record says about one file: its place for the guest and its numbers.
struct File {
  std::string guest_path;
  int32_t dev = 0;
  uint64_t ino = 0;
  int32_t mode = 0;
  uint32_t uid = 0;
};

void file_args(Record& r, const File& f, bool compact) {
  r.arg(kArgString, f.guest_path.c_str(), f.guest_path.size() + 1);
  if (compact) {
    // struct fse_info up to nlink: ino, dev, mode, uid, document id.
    struct __attribute__((packed)) {
      uint64_t ino;
      int32_t dev, mode;
      uint32_t uid, document;
    } info = {f.ino, f.dev, f.mode, f.uid, 0};
    r.arg(kArgFinfo, &info, sizeof info);
    return;
  }
  r.arg(kArgDev, &f.dev, 4);
  r.arg(kArgIno, &f.ino, 8);
  r.arg(kArgMode, &f.mode, 4);
  r.arg(kArgUid, &f.uid, 4);
  const uint32_t document = 0;
  r.arg(kArgGid, &document, 4);
}

void send(int32_t type, const File& a, const File* b) {
  const uint64_t now = commpage::absolute_time();
  std::lock_guard<std::mutex> hold(g_lock);
  for (Stream& s : g_streams) {
    if (s.write_fd < 0) continue;
    if (s.dropped) {
      // What XNU writes before the next record after it lost some: the type, a pid 0, done.
      Record lost;
      lost.value<int32_t>(kEventsDropped);
      lost.value<int32_t>(0);
      lost.value<uint16_t>(kArgDone);
      if (write(s.write_fd, lost.bytes, lost.size) != static_cast<ssize_t>(lost.size)) continue;
      s.dropped = false;
    }
    Record r;
    // One change per record. Extended readers only get combined flags for batched events.
    r.value<int32_t>(type);
    r.value<int32_t>(0);
    file_args(r, a, s.compact);
    if (b) file_args(r, *b, s.compact);
    r.arg(kArgInt64, &now, 8);
    r.value<uint16_t>(kArgDone);
    if (!r.fits) continue;
    // The pipe is full if the reader is slow: the record is lost, and the reader is told.
    if (write(s.write_fd, r.bytes, r.size) != static_cast<ssize_t>(r.size)) s.dropped = true;
    else s.newest = now;
  }
}

void all_dropped() {
  std::lock_guard<std::mutex> hold(g_lock);
  for (Stream& s : g_streams)
    if (s.write_fd >= 0) s.dropped = true;
}

std::string guest_of(const std::string& host, bool* on_data = nullptr) {
  if (on_data) *on_data = false;
  char guest[path::kMax];
  if (!path::to_guest(host.c_str(), guest)) return host;
  // XNU records the canonical path without firmlinks. fseventsd registers
  // this same prefix via ATTR_CMNEXT_NOFIRMLINKPATH. Never walk it on Linux.
  if (!path::in_share(host.c_str())) {
    if (macdata::joined(guest)) {
      if (on_data) *on_data = true;
      return std::string(macdata::kOn) + guest;
    }
    constexpr size_t on_len = sizeof(macdata::kOn) - 1;
    if (darwin::g_macos_ssv && !strncmp(guest, macdata::kOn, on_len) &&
        (!guest[on_len] || guest[on_len] == '/')) {
      if (on_data) *on_data = true;
    }
  }
  return guest;
}

// Classify only actual guest homes. The Linux projection and shared paths
// keep their independent watch policy, even when a component is "Library".
enum class Zone { Other, Users, Home, Ordinary, Library, CloudRoot, Cloud, Excluded };

const std::string& users() {
  static const std::string prefix = std::string(path::root()) + "/Users";
  return prefix;
}

Zone zone(const std::string& host) {
  const auto& prefix = users();
  if (host == prefix) return Zone::Users;
  if (host.size() <= prefix.size() || host[prefix.size()] != '/' ||
      host.compare(0, prefix.size(), prefix) != 0) return Zone::Other;
  std::string_view rest(host.data() + prefix.size() + 1, host.size() - prefix.size() - 1);
  if (rest.empty() || rest.front() == '.') return Zone::Excluded;
  auto slash = rest.find('/');
  if (slash == rest.npos) return Zone::Home;
  rest.remove_prefix(slash + 1);
  slash = rest.find('/');
  if (rest.substr(0, slash) != "Library") return Zone::Ordinary;
  if (slash == rest.npos) return Zone::Library;
  rest.remove_prefix(slash + 1);
  slash = rest.find('/');
  for (const char* name : kCloudRoots)
    if (rest.substr(0, slash) == name) return slash == rest.npos ? Zone::CloudRoot : Zone::Cloud;
  return Zone::Excluded;
}

// Resolve one component at a time from the canonical guest root. A home,
// Library or provider can be atomically replaced with a link at any point.
int home_dir(const std::string& folder) {
  constexpr int flags = O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
  int fd = open(path::root(), flags);
  size_t at = users().size() - strlen("Users");
  while (at < folder.size() && fd >= 0) {
    size_t next = folder.find('/', at);
    int child = openat(fd, folder.substr(at, next - at).c_str(), flags);
    close(fd);
    fd = child;
    if (next == folder.npos) break;
    at = next + 1;
  }
  return fd;
}

bool metadata(const std::string& host, struct stat* st, bool record = false) {
  const Zone z = zone(host);
  if (z == Zone::Other || z == Zone::Users) return lstat(host.c_str(), st) == 0;
  const auto slash = host.rfind('/');
  int fd = home_dir(host.substr(0, slash));
  if (fd < 0) return false;
  const char* name = host.c_str() + slash + 1;
  bool ok;
  if (record && darwin::g_macos_ssv) {
    const int leaf = openat(fd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    ok = leaf >= 0 && fstat(leaf, st) == 0;
    if (ok) darwin::apply_guest_mode(*st, host.c_str(), leaf, false);
    if (leaf >= 0) close(leaf);
  } else {
    ok = fstatat(fd, name, st, AT_SYMLINK_NOFOLLOW) == 0;
  }
  close(fd);
  return ok;
}

// The file of a host path as a record has it. `gone`: the file is deleted, so its numbers
// are those of its folder with a mode for its kind.
File file_of(const std::string& host, bool gone, bool was_dir) {
  File f;
  bool data;
  f.guest_path = guest_of(host, &data);
  struct stat st {};
  if (!gone && metadata(host, &st, true)) {
    f.dev = data ? macdata::kData : static_cast<int32_t>(st.st_dev);
    f.ino = data ? macdata::object_id(st) : st.st_ino;
    f.mode = static_cast<int32_t>(st.st_mode);
    f.uid = st.st_uid;
    return f;
  }
  const std::string folder = host.substr(0, host.rfind('/'));
  if (metadata(folder, &st, true)) {
    f.dev = data ? macdata::kData : static_cast<int32_t>(st.st_dev);
    f.uid = st.st_uid;
  }
  f.ino = 1;
  f.mode = was_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
  return f;
}

void erase_watch(int wd) {
  const auto it = g_watches.find(wd);
  if (it == g_watches.end()) return;
  if (it->second.cloud) --g_cloud_count;
  g_watches.erase(it);
}

// inotify watches follow the inode through renames. Remove the whole old
// subtree, especially when an item moves into an unobserved private folder.
void forget(const std::string& folder, bool removed_library = false) {
  for (auto it = g_watches.begin(); it != g_watches.end();) {
    const auto& current = it->second.folder;
    if (current != folder && !(current.size() > folder.size() && current[folder.size()] == '/' &&
          current.compare(0, folder.size(), folder) == 0)) { ++it; continue; }
    if (removed_library && zone(current) == Zone::CloudRoot)
      send(kDelete, file_of(current, true, true), nullptr);
    if (it->second.cloud) --g_cloud_count;
    inotify_rm_watch(g_inotify, it->first);
    it = g_watches.erase(it);
  }
}

std::string child_path(const inotify_event* event) {
  const auto it = g_watches.find(event->wd);
  if (it == g_watches.end()) return {};
  const Watch& parent = it->second;
  const std::string host = parent.folder + "/" + event->name;
  const Zone z = zone(host);
  if (z == Zone::Other) return host;
  if (z == Zone::Excluded || host.size() >= path::kMax ||
      ((z == Zone::Library || z == Zone::CloudRoot) && !(event->mask & IN_ISDIR))) return {};
  // Ignore stale event names if an ancestor or the watched directory itself
  // has already moved, disappeared, or been exchanged for a different inode.
  struct stat st {};
  if (!metadata(parent.folder, &st) || !S_ISDIR(st.st_mode) ||
      st.st_dev != parent.device || st.st_ino != parent.inode) return {};
  return host;
}

// A newly arrived folder may contain files created before its first watch.
void watch(const std::string& folder, int depth, bool announce) {
  const Zone z = zone(folder);
  const bool cloud = z == Zone::Library || z == Zone::CloudRoot || z == Zone::Cloud;
  if (z == Zone::Excluded || (z != Zone::Other && folder.size() >= path::kMax)) return;
  if (cloud ? g_cloud_count >= kMostCloudWatches : g_watches.size() - g_cloud_count >= kMostWatches)
    return;
  if (z == Zone::CloudRoot) depth = kCloudDepth;
  if (z == Zone::Cloud) {
    if (g_cloud_count >= kMostCloudWatches - kReservedRoots) return;
    // A later IN_CREATE must not restart the depth budget at each level.
    int remaining = kCloudDepth;
    const auto marker = folder.find("/Library/", users().size() + 1);
    for (size_t i = marker + sizeof("/Library/") - 1; i < folder.size(); ++i)
      if (folder[i] == '/' && --remaining < 0) return;
    depth = remaining;
  }
  const uint32_t mask = z == Zone::Library ?
      IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO : kMask;
  // For guest homes, attach to the directory we validated, never to a
  // newly resolved string. The /proc link is to our own open descriptor.
  int fd = -1;
  struct stat st {};
  int wd;
  if (z != Zone::Other) {
    fd = home_dir(folder);
    if (fd < 0) return;
    if (fstat(fd, &st)) { close(fd); return; }
    char pinned[48];
    snprintf(pinned, sizeof pinned, "/proc/self/fd/%d", fd);
    wd = inotify_add_watch(g_inotify, pinned, mask | IN_ONLYDIR);
  } else {
    wd = inotify_add_watch(g_inotify, folder.c_str(), mask | IN_ONLYDIR | IN_DONT_FOLLOW);
  }
  if (wd < 0) { if (fd >= 0) close(fd); return; }
  erase_watch(wd);
  g_watches.emplace(wd, Watch{folder, st.st_dev, st.st_ino, cloud});
  if (cloud) ++g_cloud_count;
  if (z == Zone::Library) {
    // Never enumerate Library. Only inspect the two exact names, including
    // on replacement or when a pre-populated Library arrives after login.
    for (const char* name : kCloudRoots) {
      if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) continue;
      std::string child = folder + "/" + name;
      if (announce) send(kCreateDir, file_of(child, false, true), nullptr);
      watch(child, kCloudDepth, announce);
    }
    close(fd);
    return;
  }
  if (z == Zone::Home) watch(folder + "/Library", 0, announce);
  if (depth <= 0 && !announce) { if (fd >= 0) close(fd); return; }
  DIR* dir = fd >= 0 ? fdopendir(fd) : opendir(folder.c_str());
  if (!dir) { if (fd >= 0) close(fd); return; }
  while (dirent* e = readdir(dir)) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (z == Zone::Users && e->d_name[0] == '.') continue;
    if (z == Zone::Home && !strcmp(e->d_name, "Library")) continue;
    const std::string child = folder + "/" + e->d_name;
    if (z != Zone::Other && child.size() >= path::kMax) continue;
    bool is_dir = e->d_type == DT_DIR;
    if (z != Zone::Other && e->d_type == DT_UNKNOWN)
      is_dir = fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
    if (announce) send(is_dir ? kCreateDir : kCreateFile, file_of(child, false, is_dir), nullptr);
    if (is_dir && depth > 0) watch(child, depth - 1, announce);
  }
  closedir(dir);
}

void* watcher(void*) {
  const std::string root = path::root();
  watch(users(), 13, false);
  for (const char* top : {"/Applications", "/Volumes", "/private/tmp"}) watch(root + top, 0, false);
  // Watch the Data volume Trash tree so Finder/Dock observe Trash updates on
  // /System/Volumes/Data/.Trashes/<uid> alongside /Users/<user>/.Trash.
  watch(root + "/System/Volumes/Data/.Trashes", 2, false);
  if (*path::linux_host()) {
    watch(path::linux_host(), 0, false);
    watch(std::string(path::linux_host()) + "/home", 2, false);
  }
  if (path::share_host()[0]) watch(path::share_host(), 8, false);

  // If a whole Library moves to a backup name in a home, do not descend
  // into that tree as though it were a newly visible ordinary directory.
  // A rename pair may straddle two inotify reads.
  uint32_t moved_library = 0;
  alignas(inotify_event) char buffer[16384];
  for (;;) {
    const ssize_t got = read(g_inotify, buffer, sizeof buffer);
    if (got <= 0) {
      if (got < 0 && errno == EINTR) continue;
      break;
    }
    for (ssize_t at = 0; at < got;) {
      auto* e = reinterpret_cast<inotify_event*>(buffer + at);
      at += static_cast<ssize_t>(sizeof(inotify_event) + e->len);
      if (e->mask & IN_Q_OVERFLOW) {
        all_dropped();
        forget(users());
        watch(users(), 13, false);
        watch(root + "/System/Volumes/Data/.Trashes", 2, false);
        continue;
      }
      if (e->mask & IN_IGNORED) {
        erase_watch(e->wd);
        continue;
      }
      if (!e->mask || !e->len) continue;
      const std::string host = child_path(e);
      if (host.empty()) continue;
      const bool is_dir = (e->mask & IN_ISDIR) != 0;
      const Zone z = zone(host);
      if (is_dir && (e->mask & (IN_MOVED_FROM | IN_DELETE)) && z != Zone::Other)
        forget(host, z == Zone::Library);
      if ((e->mask & IN_MOVED_TO) && e->cookie && e->cookie == moved_library) {
        moved_library = 0;
        if (z != Zone::Library) continue;
      }
      // Filter both halves of a rename independently. A move into or out
      // of an excluded subtree becomes a one-sided deletion or creation.
      if (z == Zone::Library) {
        if (e->mask & IN_MOVED_FROM) moved_library = e->cookie;
        // An atomic exchange may deliver MOVED_FROM after MOVED_TO.
        // Inspect the directory currently in place on either notification.
        watch(host, 0, true);
        continue;
      }
      if (e->mask & IN_MOVED_FROM) {
        // A move inside the watched folders has its second half in the same read, with the
        // same cookie. Without one the file left: for the guest it is deleted.
        inotify_event* to = nullptr;
        for (ssize_t next = at; next < got;) {
          auto* n = reinterpret_cast<inotify_event*>(buffer + next);
          next += static_cast<ssize_t>(sizeof(inotify_event) + n->len);
          if ((n->mask & IN_MOVED_TO) && n->cookie == e->cookie) {
            to = n;
            break;
          }
        }
        const std::string dest = to ? child_path(to) : std::string();
        if (!dest.empty() && zone(dest) != Zone::Library) {
          File from = file_of(dest, false, is_dir), into = from;  // the file is at its new place
          from.guest_path = guest_of(host);
          send(kRename, from, &into);
          to->mask = 0;  // done
          if (is_dir) watch(dest, 8, false);
        } else {
          send(kDelete, file_of(host, true, is_dir), nullptr);
        }
      } else if (e->mask & (IN_CREATE | IN_MOVED_TO)) {
        send(is_dir ? kCreateDir : kCreateFile, file_of(host, false, is_dir), nullptr);
        if (is_dir) watch(host, 8, true);
      } else if (e->mask & IN_DELETE) {
        send(kDelete, file_of(host, true, is_dir), nullptr);
      } else if (e->mask & IN_CLOSE_WRITE) {
        send(kContentModified, file_of(host, false, false), nullptr);
      } else if (e->mask & IN_ATTRIB) {
        send(kStatChanged, file_of(host, false, is_dir), nullptr);
      }
      if (z == Zone::CloudRoot && (e->mask & (IN_DELETE | IN_MOVED_FROM))) {
        struct stat st {};
        if (metadata(host, &st) && S_ISDIR(st.st_mode)) {
          send(kCreateDir, file_of(host, false, true), nullptr);
          watch(host, kCloudDepth, true);
        }
      }
    }
  }
  return nullptr;
}

Stream* stream_of(int fd) {
  for (Stream& s : g_streams)
    if (s.read_fd == fd && s.write_fd >= 0) return &s;
  return nullptr;
}

}  // namespace

int clone_stream() {
  std::lock_guard<std::mutex> hold(g_lock);
  Stream* free_one = nullptr;
  for (Stream& s : g_streams)
    if (s.write_fd < 0 && !free_one) free_one = &s;
  if (!free_one) return -1;
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_DIRECT) != 0) return -1;
  fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
  *free_one = Stream{fds[0], fds[1], false, false, false, 0};
  if (!g_watching) {
    g_inotify = inotify_init1(IN_CLOEXEC);
    if (g_inotify >= 0 && create_host_thread(&g_thread, nullptr, watcher, nullptr) == 0) g_watching = true;
    else ILOG(kMissing, "fsevents: no watcher thread, the streams stay empty");
  }
  return fds[0];
}

bool stream_ioctl(int fd, uint32_t request, uint64_t arg, int* result) {
  std::lock_guard<std::mutex> hold(g_lock);
  Stream* s = stream_of(fd);
  if (!s) return false;
  *result = 0;
  switch (request) {
    case 0x20007365u: s->compact = true; break;   // FSEVENTS_WANT_COMPACT_EVENTS, _IO('s', 101)
    case 0x20007366u: s->extended = true; break;  // FSEVENTS_WANT_EXTENDED_INFO, _IO('s', 102)
    case 0x800c7364u: break;                      // FSEVENTS_DEVICE_FILTER: every device is reported
    case 0x40087367u: {  // FSEVENTS_GET_CURRENT_ID
      // The time of the newest record of this stream, as in XNU, not the time now: a
      // reader waits until it has read the record with this time (FileIDTree of
      // CoreServicesInternal does), and with the time now it would wait without end.
      if (!vm::range_in_guest(arg, 8)) *result = EFAULT;
      else memcpy(reinterpret_cast<void*>(arg), &s->newest, 8);
      break;
    }
    default: return false;  // FIONBIO and the others: as for any pipe
  }
  return true;
}

}  // namespace tuxintosh::fsevents
