// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard of the guest, shared with the host. The session program starts itself a
// second time with the argument --clipboard, and that process runs clipboard_run.
//
// The text travels through two files in a folder of the user (kClipboardFolder below, under
// the home folder). The root of the guest is a folder of the host, so the window of Apfelkern
// (shell/ClipboardShare.cpp) reads and writes the same files.
//
//   to-guest   The window writes the text of the host clipboard here. This program puts it
//              on the general pasteboard and deletes the file.
//   to-host    This program writes the text of the general pasteboard here when it changes.
//              The window puts it on the host clipboard and deletes the file.
//
// Each side writes a file under another name first and then renames it, so the reader never
// sees a part of a text. Only plain text is shared, up to kMost bytes.
//
// No header of Apple's is used. The pasteboard is NSPasteboard of AppKit, a public class.
// Its methods are called through the Objective-C runtime (objc_msgSend), whose functions
// are public interfaces of libobjc.
typedef unsigned long usize;
typedef long isize;

extern void* dlopen(const char* path, int mode);
extern void* dlsym(void* image, const char* name);
extern int open(const char* path, int flags, ...);
extern isize read(int fd, void* buffer, usize size);
extern isize write(int fd, const void* buffer, usize size);
extern int close(int fd);
extern int unlink(const char* path);
extern int rename(const char* from, const char* to);
extern int mkdir(const char* path, unsigned short mode);
extern int usleep(unsigned microseconds);
extern int snprintf(char*, usize, const char*, ...);
extern int dprintf(int, const char*, ...);

enum { kReadOnly = 0, kWriteOnly = 1, kCreate = 0x200, kTruncate = 0x400 };  // O_* of Darwin
enum { kMost = 1 << 20 };
static const char kClipboardFolder[] = "Library/Caches/Apfelkern";

typedef void* id;
static id (*get_class)(const char*);
static void* (*selector)(const char*);
static void* message;  // objc_msgSend, cast to the type of each call
static void* (*pool_push)(void);
static void (*pool_pop)(void*);

static id send0(id to, const char* name) { return ((id (*)(id, void*))message)(to, selector(name)); }
static id send1(id to, const char* name, const void* a) {
  return ((id (*)(id, void*, const void*))message)(to, selector(name), a);
}
static id send2(id to, const char* name, const void* a, const void* b) {
  return ((id (*)(id, void*, const void*, const void*))message)(to, selector(name), a, b);
}

static usize length_of(const char* s) {
  usize n = 0;
  while (s[n]) ++n;
  return n;
}

// Reads a whole file of at most kMost bytes into `text` and ends it with 0. -1: no file.
static isize read_file(const char* path, char* text) {
  int fd = open(path, kReadOnly);
  if (fd < 0) return -1;
  isize n = 0;
  for (;;) {
    isize got = read(fd, text + n, kMost - n);
    if (got <= 0) break;
    n += got;
    if (n == kMost) break;
  }
  close(fd);
  text[n] = 0;
  return n;
}

static void write_file(const char* path, const char* part, const char* text, usize n) {
  int fd = open(part, kWriteOnly | kCreate | kTruncate, 0600);
  if (fd < 0) return;
  usize done = 0;
  while (done < n) {
    isize put = write(fd, text + done, n - done);
    if (put <= 0) break;
    done += put;
  }
  close(fd);
  if (done == n) rename(part, path);
  else unlink(part);
}

// Apfelkern: this helper already runs AppKit as the signed-in GUI user.
// A solo Super tap requests only the installed Spotlight app. In particular,
// never evaluate or read the marker as text, a URL or a command.
static void open_spotlight(void) {
  id workspace = send0(get_class("NSWorkspace"), "sharedWorkspace");
  id path = send1(get_class("NSString"), "stringWithUTF8String:",
                  "/System/Library/CoreServices/Spotlight.app");
  id url = send1(get_class("NSURL"), "fileURLWithPath:", path);
  signed char (*open_url)(id, void*, id) = (signed char (*)(id, void*, id))message;
  if (workspace && url && open_url(workspace, selector("openURL:"), url)) return;
  // Tahoe registers this URL with Spotlight. Use it only if LaunchServices
  // explicitly rejects the application URL, avoiding a second toggle.
  id apps = send1(get_class("NSString"), "stringWithUTF8String:", "spotlight://apps");
  url = send1(get_class("NSURL"), "URLWithString:", apps);
  if (!workspace || !url || !open_url(workspace, selector("openURL:"), url))
    dprintf(2, "apfelkern-session: Spotlight could not be opened\n");
}

int clipboard_run(const char* home) {
  void* objc = dlopen("/usr/lib/libobjc.A.dylib", 1);
  void* appkit = dlopen("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit", 1);
  if (!objc || !appkit) {
    dprintf(2, "apfelkern-session: clipboard: AppKit did not load\n");
    return 1;
  }
  get_class = dlsym(objc, "objc_getClass");
  selector = dlsym(objc, "sel_registerName");
  message = dlsym(objc, "objc_msgSend");
  pool_push = dlsym(objc, "objc_autoreleasePoolPush");
  pool_pop = dlsym(objc, "objc_autoreleasePoolPop");
  if (!get_class || !selector || !message || !pool_push || !pool_pop) return 1;

  static char folder[1024], to_guest[1100], to_host[1100], to_host_part[1100], caches[1024];
  snprintf(caches, sizeof caches, "%s/Library/Caches", home);
  snprintf(folder, sizeof folder, "%s/%s", home, kClipboardFolder);
  static char spotlight[1100];
  snprintf(spotlight, sizeof spotlight, "%s/open-spotlight", folder);
  snprintf(to_guest, sizeof to_guest, "%s/to-guest", folder);
  snprintf(to_host, sizeof to_host, "%s/to-host", folder);
  snprintf(to_host_part, sizeof to_host_part, "%s/to-host.part", folder);
  mkdir(caches, 0700);
  mkdir(folder, 0700);

  static char text[kMost + 1];
  void* pool = pool_push();
  id board = send0(get_class("NSPasteboard"), "generalPasteboard");
  id plain = send1(get_class("NSString"), "stringWithUTF8String:", "public.utf8-plain-text");
  if (!board || !plain) {
    dprintf(2, "apfelkern-session: clipboard: no general pasteboard\n");
    return 1;
  }
  dprintf(2, "apfelkern-session: clipboard: sharing through %s\n", folder);
  // The count that the pasteboard gives goes up with each change. The text of the guest
  // goes to the host from the first change on, not the text that was there at the start.
  long seen = ((long (*)(id, void*))message)(board, selector("changeCount"));
  for (;;) {
    void* turn = pool_push();
    isize n = read_file(to_guest, text);
    if (n >= 0) {
      unlink(to_guest);
      id string = n > 0 ? send1(get_class("NSString"), "stringWithUTF8String:", text) : 0;
      if (string) {
        send0(board, "clearContents");
        send2(board, "setString:forType:", string, plain);
        // This change came from the host: it does not go back.
        seen = ((long (*)(id, void*))message)(board, selector("changeCount"));
      }
    }
    long count = ((long (*)(id, void*))message)(board, selector("changeCount"));
    if (count != seen) {
      seen = count;
      id string = send1(board, "stringForType:", plain);
      const char* utf8 = string ? (const char*)send0(string, "UTF8String") : 0;
      if (utf8) {
        usize length = length_of(utf8);
        if (length && length <= kMost) write_file(to_host, to_host_part, utf8, length);
      }
    }
    pool_pop(turn);
    // Check the one-shot request promptly without polling the pasteboard
    // more often. This helper runs even when clipboard sharing is off.
    for (int i = 0; i < 4; ++i) {
      if (unlink(spotlight) == 0) {
        void* scope = pool_push();
        open_spotlight();
        pool_pop(scope);
      }
      usleep(75000);
    }
  }
  pool_pop(pool);
  return 0;
}
