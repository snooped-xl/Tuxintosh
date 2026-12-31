// SPDX-License-Identifier: GPL-3.0-or-later
// Freestanding (no MacOSX.sdk) Finder DMG viewer for Apfelkern.
// Mirrors guest/disk-opener/DiskImageOpener.m.
#include "queue_nosdk.h"

extern Class objc_allocateClassPair(Class, const char*, usize);
extern void objc_registerClassPair(Class);
extern BOOL class_addMethod(Class, SEL, void*, const char*);

extern void* CFRunLoopGetCurrent(void);
extern void CFRunLoopAddTimer(void*, void*, void*);
extern void* CFRunLoopTimerCreate(void*, double, double, usize, long, void (*)(void*, void*), void*);
extern void CFRunLoopTimerInvalidate(void*);
extern void* kCFRunLoopCommonModes;

extern int LSRegisterURL(const void*, u8);
extern const void* LSCopyDefaultRoleHandlerForContentType(const void*, u32);
extern int LSSetDefaultRoleHandlerForContentType(const void*, u32, const void*);

extern void dispatch_async(void*, void (^)(void));
extern char _dispatch_main_q;

extern void* OBJC_CLASS_$_NSApplication;
extern void* OBJC_CLASS_$_UTType;

typedef struct {
  double x, y, w, h;
} NSRect;

static const char kIdentifier[] = "org.apfelkern.diskimageopener";
static const char kUDIF[] = "com.apple.disk-image-udif";
static const char kMounter[] = "/System/Library/CoreServices/DiskImageMounter.app";
static const char kSavedViewer[] = "PriorUDIFViewer";
static const double kTimeout = 180.0;
enum { kLSRolesViewer = 0x00000002u };

static BOOL checkQueue(void) {
  int fd = queueFD();
  if (fd < 0) return NO;
  id idString = uniqueID();
  const char* first = nsutf8(ns_append(idString, ".part"));
  const char* second = nsutf8(ns_append(idString, ".check"));
  int probe = (first && second)
                  ? openat(fd, first, kO_WRONLY | kO_CREAT | kO_EXCL | kO_CLOEXEC | kO_NOFOLLOW, 0600)
                  : -1;
  BOOL ok = NO;
  if (probe >= 0) {
    close(probe);
    if (!renameat(fd, first, fd, second)) ok = unlinkat(fd, second, 0) == 0;
    else unlinkat(fd, first, 0);
  }
  close(fd);
  return ok;
}

static id viewer(void) {
  const void* ref = LSCopyDefaultRoleHandlerForContentType(nsstr(kUDIF), kLSRolesViewer);
  if (!ref) return 0;
  return msg0((id)ref, "autorelease");
}

static BOOL sameID(id a, id b) {
  if (!a || !b || !msg_ul(a, "length") || !msg_ul(b, "length")) return NO;
  return ((long (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("caseInsensitiveCompare:"), b) == 0;
}

static int configure(BOOL change, BOOL restore) {
  id app = msg0((id)objc_getClass("NSBundle"), "mainBundle");
  id bid = msg0(app, "bundleIdentifier");
  if (!sameID(bid, nsstr(kIdentifier))) {
    fprintf(__stderrp, "Run the executable inside the installed application bundle.\n");
    return 1;
  }
  BOOL ready = checkQueue();
  printf("Disk image queue: %s\n", ready ? "read/write" : "unavailable");
  if (change && !restore && !ready) return 2;
  if (change && !restore) {
    int result = LSRegisterURL(msg0(app, "bundleURL"), 1);
    if (result) {
      fprintf(__stderrp, "LaunchServices registration failed (%d).\n", result);
      return 3;
    }
  }
  void* volatile ut_ref = &OBJC_CLASS_$_UTType;
  (void)ut_ref;
  id type = msg1((id)objc_getClass("UTType"), "typeWithFilenameExtension:", nsstr("dmg"));
  id type_id = type ? msg0(type, "identifier") : 0;
  printf(".dmg type: %s\n", type_id ? nsutf8(type_id) : "unknown");
  if (!ns_eq(type_id, kUDIF) && !restore) {
    fprintf(__stderrp, "No change made to the broader disk-image default.\n");
    return 4;
  }
  id before = viewer();
  id prefs = msg0((id)objc_getClass("NSUserDefaults"), "standardUserDefaults");
  id prior = msg1(prefs, "stringForKey:", nsstr(kSavedViewer));
  id wanted = restore ? ((prior && msg_ul(prior, "length")) ? prior : nsstr("com.apple.DiskImageMounter"))
                      : nsstr(kIdentifier);
  if (change && !sameID(before, wanted)) {
    if (restore && !sameID(before, nsstr(kIdentifier))) {
      fprintf(__stderrp, "A different viewer is already selected. No change made.\n");
      return 5;
    }
    if (!restore) {
      id save = (before && msg_ul(before, "length")) ? before : nsstr("com.apple.DiskImageMounter");
      msg2(prefs, "setObject:forKey:", save, nsstr(kSavedViewer));
      msg_b0(prefs, "synchronize");
    }
    int status = LSSetDefaultRoleHandlerForContentType(nsstr(kUDIF), kLSRolesViewer, wanted);
    printf("LaunchServices viewer change: %d\n", status);
    if (status) return 6;
  }
  id current = viewer();
  id ws = msg0((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
  id openURL = type ? msg1(ws, "URLForApplicationToOpenContentType:", type) : 0;
  id resolved_bundle = openURL ? msg1((id)objc_getClass("NSBundle"), "bundleWithURL:", openURL) : 0;
  id resolved = resolved_bundle ? msg0(resolved_bundle, "bundleIdentifier") : 0;
  printf("Viewer: %s\nFinder default: %s\n",
         current ? nsutf8(current) : "unknown",
         resolved ? nsutf8(resolved) : "unknown");
  BOOL correct = sameID(current, wanted) && sameID(resolved, wanted);
  if (!correct) fprintf(__stderrp, "The selected application could not be verified.\n");
  return !correct ? 7 : (!ready && !restore ? 2 : 0);
}

static BOOL permittedDirectory(id path) {
  if (!path || !msg_b0(path, "isAbsolutePath") || !ns_eq_id(path, msg0(path, "stringByStandardizingPath")))
    return NO;
  if (isVolumePath(path)) {
    struct darwin_stat64 st;
    struct darwin_statfs64 fs;
    const char* name = nsfsrep(path);
    if (!name || lstat64_darwin(name, &st) || (st.mode & kS_IFMT) != kS_IFDIR ||
        statfs64_darwin(name, &fs) || !(fs.f_flags & kMNT_RDONLY) ||
        !memchr(fs.f_mntonname, 0, sizeof fs.f_mntonname) ||
        strcmp(fs.f_mntonname, name) ||
        !memchr(fs.f_mntfromname, 0, sizeof fs.f_mntfromname))
      return NO;
    return isDiskDevice(nsstr(fs.f_mntfromname));
  }
  id root = msg1(NSHomeDirectory(), "stringByAppendingPathComponent:", nsstr("Downloads/Opened Disk Images"));
  if (!ns_eq_id(msg0(path, "stringByDeletingLastPathComponent"), root)) return NO;
  struct darwin_stat64 st;
  const char* rep = nsfsrep(path);
  if (!rep || lstat64_darwin(rep, &st) || (st.mode & kS_IFMT) != kS_IFDIR) return NO;
  id actual = msg0(path, "stringByResolvingSymlinksInPath");
  id ws = msg0((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
  return ns_eq_id(actual, path) && !msg_b1(ws, "isFilePackageAtPath:", path);
}

// Singleton opener state (one NSApplication delegate per process).
static id g_files = 0;    // NSMutableDictionary<token, source>
static id g_started = 0;  // NSMutableDictionary<token, NSNumber(double)>
static void* g_poll_timer = 0;
static id g_panel = 0;
static id g_text = 0;
static void* g_dismiss_timer = 0;
static BOOL g_last_open_was_volume = NO;

static void dismiss_cb(void* timer, void* info) {
  (void)timer;
  (void)info;
  void* pool = objc_autoreleasePoolPush();
  if (g_panel) msg1(g_panel, "orderOut:", 0);
  if (g_dismiss_timer) {
    CFRunLoopTimerInvalidate(g_dismiss_timer);
    CFRelease(g_dismiss_timer);
    g_dismiss_timer = 0;
  }
  objc_autoreleasePoolPop(pool);
}

static void show_notice(id message, double seconds) {
  if (!g_panel) {
    id p = msg0((id)objc_getClass("NSPanel"), "alloc");
    NSRect frame = {0.0, 0.0, 420.0, 102.0};
    // Titled (1) | Closable (2) | NonactivatingPanel (128) = 131; NSBackingStoreBuffered = 2
    g_panel = ((id (*)(id, SEL, NSRect, usize, usize, BOOL))objc_msgSend)(
        p, sel_registerName("initWithContentRect:styleMask:backing:defer:"),
        frame, 131ul, 2ul, NO);
    msg1(g_panel, "setTitle:", nsstr("Disk Image Opener"));
    ((void (*)(id, SEL, BOOL))objc_msgSend)(g_panel, sel_registerName("setReleasedWhenClosed:"), NO);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(g_panel, sel_registerName("setHidesOnDeactivate:"), NO);
    ((void (*)(id, SEL, long))objc_msgSend)(g_panel, sel_registerName("setLevel:"), 3L);  // NSFloatingWindowLevel
    g_text = msg1((id)objc_getClass("NSTextField"), "wrappingLabelWithString:", nsstr(""));
    objc_retain(g_text);
    NSRect tf = {20.0, 12.0, 380.0, 72.0};
    ((void (*)(id, SEL, NSRect))objc_msgSend)(g_text, sel_registerName("setFrame:"), tf);
    msg1(msg0(g_panel, "contentView"), "addSubview:", g_text);
    msg0(g_panel, "center");
  }
  msg1(g_text, "setStringValue:", message);
  msg0(g_panel, "orderFrontRegardless");
  if (g_dismiss_timer) {
    CFRunLoopTimerInvalidate(g_dismiss_timer);
    CFRelease(g_dismiss_timer);
    g_dismiss_timer = 0;
  }
  g_dismiss_timer = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent() + seconds, 0.0, 0, 0, dismiss_cb, 0);
  if (g_dismiss_timer) CFRunLoopAddTimer(CFRunLoopGetCurrent(), g_dismiss_timer, kCFRunLoopCommonModes);
}

static void handleReply(id reply) {
  id lines = msg1(reply, "componentsSeparatedByString:", nsstr("\n"));
  usize count = lines ? msg_ul(lines, "count") : 0;
  id first = count > 0 ? msg_ul1(lines, "objectAtIndex:", 0) : 0;
  if (ns_eq(first, "ERR")) {
    id msg = (count > 1 && msg_ul(msg_ul1(lines, "objectAtIndex:", 1), "length") > 0)
                 ? msg_ul1(lines, "objectAtIndex:", 1)
                 : nsstr("This disk image could not be opened.");
    show_notice(msg, 16.0);
    return;
  }
  id target = count >= 2 ? msg_ul1(lines, "objectAtIndex:", 1) : 0;
  if (!ns_eq(first, "OK") || !target || !permittedDirectory(target)) {
    show_notice(nsstr("The disk image service did not return a valid volume or folder."), 14.0);
    return;
  }
  g_last_open_was_volume = isVolumePath(target);
  id folder = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(
      (id)objc_getClass("NSURL"), sel_registerName("fileURLWithPath:isDirectory:"), target, YES);
  id finder = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(
      (id)objc_getClass("NSURL"), sel_registerName("fileURLWithPath:isDirectory:"),
      nsstr("/System/Library/CoreServices/Finder.app"), YES);
  id urls = msg1((id)objc_getClass("NSArray"), "arrayWithObject:", folder);
  id cfg = msg0((id)objc_getClass("NSWorkspaceOpenConfiguration"), "configuration");
  id ws = msg0((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
  void (^done)(id, id) = ^(id app, id err) {
    (void)app;
    if (err) {
      dispatch_async(&_dispatch_main_q, ^{
        void* p = objc_autoreleasePoolPush();
        show_notice(nsstr(g_last_open_was_volume
                              ? "In Finder, choose Go to Folder and enter /Volumes to see the mounted image."
                              : "Open the Opened Disk Images folder in Downloads to see the extracted files."),
                    16.0);
        objc_autoreleasePoolPop(p);
      });
    }
  };
  ((void (*)(id, SEL, id, id, id, void (^)(id, id)))objc_msgSend)(
      ws, sel_registerName("openURLs:withApplicationAtURL:configuration:completionHandler:"),
      urls, finder, cfg, done);
  if (count > 2) {
    id extra = msg_ul1(lines, "objectAtIndex:", 2);
    if (extra && msg_ul(extra, "length") > 0) show_notice(extra, 16.0);
  }
}

static void tick_cb(void* timer, void* info) {
  (void)timer;
  (void)info;
  void* pool = objc_autoreleasePoolPush();
  int dir = queueFD();
  double now = CFAbsoluteTimeGetCurrent();
  id keys = msg0(g_files, "allKeys");
  usize count = keys ? msg_ul(keys, "count") : 0;
  for (usize i = 0; i < count; ++i) {
    id token = msg_ul1(keys, "objectAtIndex:", i);
    id reply = dir >= 0 ? readReply(dir, token) : nsstr("ERR\nThe disk image service folder is unavailable.");
    id start_num = msg1(g_started, "objectForKey:", token);
    double started = start_num ? msg_d0(start_num, "doubleValue") : 0.0;
    if (!reply && (now - started) < kTimeout) continue;
    if (dir >= 0 && !reply) {
      const char* req = nsutf8(ns_append(token, ".request"));
      if (req) unlinkat(dir, req, 0);
    }
    msg1(g_files, "removeObjectForKey:", token);
    msg1(g_started, "removeObjectForKey:", token);
    handleReply(reply ? reply : nsstr("ERR\nThe disk image service did not respond within three minutes."));
  }
  if (dir >= 0) close(dir);
  if (msg_ul(g_files, "count") == 0 && g_poll_timer) {
    CFRunLoopTimerInvalidate(g_poll_timer);
    CFRelease(g_poll_timer);
    g_poll_timer = 0;
  }
  objc_autoreleasePoolPop(pool);
}

static BOOL enqueue_path(id path) {
  if (!path || !msg_b0(path, "isAbsolutePath") || !validField(path)) return NO;
  id ext = msg0(msg0(path, "pathExtension"), "lowercaseString");
  if (!ns_eq(ext, "dmg")) {
    if (!ns_eq(ext, "img") && !ns_eq(ext, "udif") && !ns_eq(ext, "dmgpart")) return NO;
    id url = msg1((id)objc_getClass("NSURL"), "fileURLWithPath:", path);
    id urls = msg1((id)objc_getClass("NSArray"), "arrayWithObject:", url);
    id mounter = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(
        (id)objc_getClass("NSURL"), sel_registerName("fileURLWithPath:isDirectory:"),
        nsstr(kMounter), YES);
    id cfg = msg0((id)objc_getClass("NSWorkspaceOpenConfiguration"), "configuration");
    id ws = msg0((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
    ((void (*)(id, SEL, id, id, id, void*))objc_msgSend)(
        ws, sel_registerName("openURLs:withApplicationAtURL:configuration:completionHandler:"),
        urls, mounter, cfg, 0);
    return YES;
  }
  id source = imageSource(path);
  struct darwin_stat64 st;
  const char* rep = nsfsrep(source);
  if (!validField(source) || !rep || lstat64_darwin(rep, &st) || (st.mode & kS_IFMT) != kS_IFREG)
    return NO;
  id vals = msg0(g_files, "allValues");
  if (vals && msg_b1(vals, "containsObject:", source)) return YES;
  if (msg_ul(g_files, "count") >= 16) return NO;
  id token = uniqueID();
  int dir = queueFD();
  id payload = msg1(nsstr("VIEW\n"), "stringByAppendingString:", source);
  BOOL sent = dir >= 0 && submit(dir, token, payload);
  if (dir >= 0) close(dir);
  if (!sent) return NO;
  msg2(g_files, "setObject:forKey:", source, token);
  id now_num = ((id (*)(id, SEL, double))objc_msgSend)(
      (id)objc_getClass("NSNumber"), sel_registerName("numberWithDouble:"), CFAbsoluteTimeGetCurrent());
  msg2(g_started, "setObject:forKey:", now_num, token);
  if (!g_poll_timer) {
    g_poll_timer = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent() + 0.15, 0.25, 0, 0, tick_cb, 0);
    if (g_poll_timer) CFRunLoopAddTimer(CFRunLoopGetCurrent(), g_poll_timer, kCFRunLoopCommonModes);
  }
  return YES;
}

static void opener_open_files(id self, SEL _cmd, id app, id paths) {
  (void)self;
  (void)_cmd;
  void* pool = objc_autoreleasePoolPush();
  BOOL ok = YES;
  usize count = paths ? msg_ul(paths, "count") : 0;
  for (usize i = 0; i < count; ++i) {
    if (!enqueue_path(msg_ul1(paths, "objectAtIndex:", i))) ok = NO;
  }
  if (!ok) {
    show_notice(nsstr("Check the disk image file and the connection to Apfelkern, then try again."), 15.0);
  }
  // NSApplicationDelegateReplySuccess = 0, NSApplicationDelegateReplyFailure = 2
  ((void (*)(id, SEL, usize))objc_msgSend)(app, sel_registerName("replyToOpenOrPrint:"), ok ? 0ul : 2ul);
  objc_autoreleasePoolPop(pool);
}

static BOOL opener_untitled(id self, SEL _cmd, id sender) {
  (void)self;
  (void)_cmd;
  (void)sender;
  void* pool = objc_autoreleasePoolPush();
  show_notice(nsstr("Double-click a DMG in Finder to open a read-only volume or a copy in Downloads."), 8.0);
  objc_autoreleasePoolPop(pool);
  return NO;
}

int main(int argc, const char* argv[]) {
  void* pool = objc_autoreleasePoolPush();
  if (argc == 2 && !strcmp(argv[1], "--status")) {
    int rc = configure(NO, NO);
    objc_autoreleasePoolPop(pool);
    return rc;
  }
  if (argc == 2 && !strcmp(argv[1], "--register")) {
    int rc = configure(YES, NO);
    objc_autoreleasePoolPop(pool);
    return rc;
  }
  if (argc == 2 && !strcmp(argv[1], "--restore")) {
    int rc = configure(YES, YES);
    objc_autoreleasePoolPop(pool);
    return rc;
  }

  g_files = objc_retain(msg0((id)objc_getClass("NSMutableDictionary"), "dictionary"));
  g_started = objc_retain(msg0((id)objc_getClass("NSMutableDictionary"), "dictionary"));

  Class cls = objc_allocateClassPair(objc_getClass("NSObject"), "Opener", 0);
  class_addMethod(cls, sel_registerName("application:openFiles:"), (void*)opener_open_files, "v@:@@");
  class_addMethod(cls, sel_registerName("applicationShouldOpenUntitledFile:"), (void*)opener_untitled, "c@:@");
  objc_registerClassPair(cls);

  void* volatile app_ref = &OBJC_CLASS_$_NSApplication;
  (void)app_ref;
  id app = msg0((id)objc_getClass("NSApplication"), "sharedApplication");
  id delegate = objc_retain(msg0((id)cls, "new"));
  msg1(app, "setDelegate:", delegate);
  msg0(app, "run");

  objc_release(delegate);
  objc_autoreleasePoolPop(pool);
  return 0;
}
