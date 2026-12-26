// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the file system events of the guest.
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
// Library folders, the top of /Applications, /Volumes and /private/tmp, and the shared
// folder (path.h). A change in another place gives no record.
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

#include "commpage.h"
#include "log.h"
#include "path.h"
#include "signals.h"
#include "vm.h"

namespace apfelkern::fsevents {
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
constexpr int32_t kCombinedEvents = 1 << 12;  // FSE_COMBINED_EVENTS in the flags of the type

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
std::map<int, std::string> g_watches;  // inotify watch -> host folder (the watcher thread's alone)
constexpr size_t kMostWatches = 4096;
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
    r.value<int32_t>(s.extended ? (type | kCombinedEvents) : type);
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

std::string guest_of(const std::string& host) {
  char guest[path::kMax];
  return path::to_guest(host.c_str(), guest) ? guest : host;
}

// The file of a host path as a record has it. `gone`: the file is deleted, so its numbers
// are those of its folder with a mode for its kind.
File file_of(const std::string& host, bool gone, bool was_dir) {
  File f;
  f.guest_path = guest_of(host);
  struct stat st {};
  if (!gone && lstat(host.c_str(), &st) == 0) {
    f.dev = static_cast<int32_t>(st.st_dev);
    f.ino = st.st_ino;
    f.mode = static_cast<int32_t>(st.st_mode);
    f.uid = st.st_uid;
    return f;
  }
  const std::string folder = host.substr(0, host.rfind('/'));
  if (lstat(folder.c_str(), &st) == 0) {
    f.dev = static_cast<int32_t>(st.st_dev);
    f.uid = st.st_uid;
  }
  f.ino = 1;
  f.mode = was_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
  return f;
}

// Watches a folder and, to `depth`, the folders in it. `announce`: the folder is new, so
// what is in it by now gets a record too (it came before the watch).
void watch(const std::string& folder, int depth, bool skip_library, bool announce) {
  if (g_watches.size() >= kMostWatches) return;
  const int wd = inotify_add_watch(g_inotify, folder.c_str(), kMask | IN_ONLYDIR | IN_DONT_FOLLOW);
  if (wd < 0) return;
  g_watches[wd] = folder;
  if (depth <= 0 && !announce) return;
  DIR* dir = opendir(folder.c_str());
  if (!dir) return;
  while (dirent* e = readdir(dir)) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    const std::string child = folder + "/" + e->d_name;
    const bool is_dir = e->d_type == DT_DIR;
    if (announce) send(is_dir ? kCreateDir : kCreateFile, file_of(child, false, is_dir), nullptr);
    if (!is_dir || depth <= 0) continue;
    if (skip_library && !strcmp(e->d_name, "Library")) continue;
    watch(child, depth - 1, false, announce);
  }
  closedir(dir);
}

void* watcher(void*) {
  const std::string root = path::root();
  // Each home folder, without its Library: the programs of the guest change that one all the time.
  if (DIR* users = opendir((root + "/Users").c_str())) {
    watch(root + "/Users", 0, false, false);
    while (dirent* e = readdir(users)) {
      if (e->d_type != DT_DIR || e->d_name[0] == '.') continue;
      watch(root + "/Users/" + e->d_name, 12, true, false);
    }
    closedir(users);
  }
  for (const char* top : {"/Applications", "/Volumes", "/private/tmp"}) watch(root + top, 0, false, false);
  // The shared folder: the user changes its files from the host.
  if (*path::linux_host()) {
    watch(path::linux_host(), 0, false, false);
    watch(std::string(path::linux_host()) + "/home", 2, false, false);
  }
  if (path::share_host()[0]) watch(path::share_host(), 8, false, false);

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
        continue;
      }
      if (e->mask & IN_IGNORED) {
        g_watches.erase(e->wd);
        continue;
      }
      const auto folder = g_watches.find(e->wd);
      if (folder == g_watches.end() || !e->len) continue;
      const std::string host = folder->second + "/" + e->name;
      const bool is_dir = (e->mask & IN_ISDIR) != 0;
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
        const auto to_folder = to ? g_watches.find(to->wd) : g_watches.end();
        if (to && to_folder != g_watches.end()) {
          const std::string dest = to_folder->second + "/" + to->name;
          File from = file_of(dest, false, is_dir), into = from;  // the file is at its new place
          from.guest_path = guest_of(host);
          send(kRename, from, &into);
          to->mask = 0;  // done
          if (is_dir) watch(dest, 8, false, false);
        } else {
          send(kDelete, file_of(host, true, is_dir), nullptr);
        }
      } else if (e->mask & (IN_CREATE | IN_MOVED_TO)) {
        send(is_dir ? kCreateDir : kCreateFile, file_of(host, false, is_dir), nullptr);
        if (is_dir) watch(host, 8, false, true);
      } else if (e->mask & IN_DELETE) {
        send(kDelete, file_of(host, true, is_dir), nullptr);
      } else if (e->mask & IN_CLOSE_WRITE) {
        send(kContentModified, file_of(host, false, false), nullptr);
      } else if (e->mask & IN_ATTRIB) {
        send(kStatChanged, file_of(host, false, is_dir), nullptr);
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

}  // namespace apfelkern::fsevents
