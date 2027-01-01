// SPDX-License-Identifier: GPL-3.0-or-later
// A read-only NSStatusItem in the user's Aqua session. Use public AppKit,
// CoreFoundation and Objective-C runtime methods, as in clipboard.c. This is a
// Linux status display, independent of Apple's Wi-Fi and Bluetooth agents.
#include "network.h"
typedef void* id;
extern void* dlopen(const char*, int);
extern void* dlsym(void*, const char*);
extern int snprintf(char*, unsigned long, const char*, ...);
extern int dprintf(int, const char*, ...);
extern int strcmp(const char*, const char*);
extern int memcmp(const void*, const void*, unsigned long);
extern int getppid(void);
extern void _exit(int);
extern void CFRelease(const void*);
extern int open(const char*, int, ...);
extern long read(int, void*, unsigned long);
extern long write(int, const void*, unsigned long);
extern int close(int);
extern int unlink(const char*);
extern int rename(const char*, const char*);
extern int getpid(void);

static int g_menu_log_fd = 2;

static void open_menu_log(void) {
  // O_WRONLY (1) | O_APPEND (0x8) | O_CREAT (0x200) | O_CLOEXEC (0x1000000) on Darwin
  int fd = open("/private/var/log/apfelkern-session.log", 1 | 0x8 | 0x200 | 0x1000000, 0644);
  if (fd >= 0) g_menu_log_fd = fd;
}

static id (*get_class)(const char*);
static id (*sel)(const char*);
static void* message;
static void* (*pool_push)(void);
static void (*pool_pop)(void*);
static id button, wireless, bluetooth, route;
static int owner;
static double (*cf_now)(void);
static void* (*cf_loop)(void);
static void* (*cf_timer_create)(void*, double, double, unsigned long, long, void (*)(void*, void*), void*);
static void (*cf_add_timer)(void*, void*, void*);
static void* cf_common_modes;

static id send(id to, const char* name) {
  return ((id (*)(id, id))message)(to, sel(name));
}
static id str(const char* text) {
  return ((id (*)(id, id, const char*))message)(get_class("NSString"), sel("stringWithUTF8String:"), text);
}

static void activate_finder_appkit(void) {
  id cls = get_class("NSRunningApplication");
  if (!cls) return;
  id list = ((id (*)(id, id, id))message)(cls, sel("runningApplicationsWithBundleIdentifier:"),
                                          str("com.apple.finder"));
  if (!list) return;
  unsigned long count = ((unsigned long (*)(id, id))message)(list, sel("count"));
  if (!count) return;
  id finder = ((id (*)(id, id, unsigned long))message)(list, sel("objectAtIndex:"), 0);
  if (!finder) return;
  // NSApplicationActivateAllWindows (1) | NSApplicationActivateIgnoringOtherApps (2)
  ((signed char (*)(id, id, unsigned long))message)(finder, sel("activateWithOptions:"), 3ul);
}

static void delayed_focus_check(void* timer, void* context) {
  (void)timer;
  (void)context;
  if (getppid() != owner) _exit(0);
  ensure_front_application(0, owner);
}

static void skylight_focus_notify(unsigned int type, void* data, unsigned int data_len, void* user_data) {
  (void)type;
  (void)data;
  (void)data_len;
  (void)user_data;
  if (getppid() != owner) _exit(0);
  ensure_front_application(0, owner);
}

static void register_skylight_observers(void) {
  void* sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight", 1);
  if (!sl) return;
  int (*main_cid)(void) = dlsym(sl, "SLSMainConnectionID");
  int (*reg_conn)(int, void (*)(unsigned int, void*, unsigned int, void*), unsigned int, void*) =
      dlsym(sl, "SLSRegisterConnectionNotifyProc");
  int (*reg)(void (*)(unsigned int, void*, unsigned int, void*), unsigned int, void*) =
      dlsym(sl, "SLSRegisterNotifyProc");
  // 1500 = app exited / process died, 1501 = app terminated, 1508 = front app changed
  static const unsigned int events[] = {1500u, 1501u, 1508u};
  int cid = main_cid ? main_cid() : 0;
  for (unsigned i = 0; i < sizeof events / sizeof events[0]; ++i) {
    int err = -1;
    if (reg_conn && cid) err = reg_conn(cid, skylight_focus_notify, events[i], 0);
    if (err && reg) err = reg(skylight_focus_notify, events[i], 0);
    dprintf(g_menu_log_fd, "tuxintosh-session: network-menu SkyLight notify %u -> %d\n", events[i], err);
  }
}

static void register_focus_observers(void) {
  register_skylight_observers();
  id ws_cls = get_class("NSWorkspace");
  if (!ws_cls) return;
  id ws = send(ws_cls, "sharedWorkspace");
  if (!ws) return;
  id nc = send(ws, "notificationCenter");
  if (!nc) return;
  // Global block (captures no local variables) so only __NSConcreteGlobalBlock is needed.
  void (^on_event)(id) = ^(id note) {
    (void)note;
    if (getppid() != owner) _exit(0);
    void* pool = pool_push();
    // Check frontmost app via NSWorkspace (LaunchServices) and activate Finder
    // directly through AppKit when no regular foreground app owns the menu bar.
    id wcls = get_class("NSWorkspace");
    id w = wcls ? send(wcls, "sharedWorkspace") : 0;
    id front = w ? send(w, "frontmostApplication") : 0;
    long policy = front ? ((long (*)(id, id))message)(front, sel("activationPolicy")) : -1;
    int fpid = front ? ((int (*)(id, id))message)(front, sel("processIdentifier")) : 0;
    if (!front || policy != 0 || fpid == owner) {
      dprintf(g_menu_log_fd, "tuxintosh-session: network-menu workspace recovery (front=%p policy=%ld fpid=%d)\n",
              front, policy, fpid);
      ensure_front_application(0, owner);
    }
    if (cf_now && cf_loop && cf_timer_create && cf_add_timer && cf_common_modes) {
      void* followup = cf_timer_create(0, cf_now() + 0.025, 0.0, 0, 0, delayed_focus_check, 0);
      if (followup) {
        cf_add_timer(cf_loop(), followup, cf_common_modes);
        CFRelease(followup);
      }
    }
    pool_pop(pool);
  };
  static const char* const names[] = {
    "NSWorkspaceDidTerminateApplicationNotification",
    "NSWorkspaceDidDeactivateApplicationNotification",
    "NSWorkspaceDidHideApplicationNotification",
  };
  for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
    ((id (*)(id, id, id, id, id, void (^)(id)))message)(
        nc, sel("addObserverForName:object:queue:usingBlock:"), str(names[i]), 0, 0, on_event);
  }
}
static void set(id to, const char* name, id value) {
  ((void (*)(id, id, id))message)(to, sel(name), value);
}
static void disable(id item, const char* selector) {
  ((void (*)(id, id, signed char))message)(item, sel(selector), 0);
}
static id row(id menu, const char* title) {
  id item = ((id (*)(id, id, id, id, id))message)(menu, sel("addItemWithTitle:action:keyEquivalent:"),
                                                 str(title), 0, str(""));
  // Keep the three read-only values legible over translucent materials.
  // A nil action makes the row informational. The menu does not auto-enable.
  if (!strcmp(title, "Managed by Linux")) disable(item, "setEnabled:");
  return item;
}
static const char* display(const char* state) {
  static const char* const labels[][2] = {
    {"connected", "Connected"}, {"connecting", "Connecting…"}, {"disconnected", "Disconnected"},
    {"hotspot", "Hotspot"}, {"on", "On"}, {"off", "Off"}, {"unavailable", "Unavailable"},
    {"wifi", "Wi-Fi"}, {"ethernet", "Ethernet"}, {"tunnel", "Tunnel"}, {"other", "Other interface"}, {"none", "No route"}
  };
  for (unsigned i = 0; i < sizeof labels / sizeof labels[0]; ++i)
    if (!strcmp(state, labels[i][0])) return labels[i][1];
  return "Unknown";
}
static void post_portal_start(const char* portal_id, int app_pid) {
  if (!portal_id || !*portal_id || app_pid <= 0) return;
  char tmp[256], dst[256], body[32];
  int nt = snprintf(tmp, sizeof tmp, "/Library/Application Support/Apfelkern/LinuxApps/.req-%d-start", getpid());
  int nd = snprintf(dst, sizeof dst, "/Library/Application Support/Apfelkern/LinuxApps/%s.start", portal_id);
  int nb = snprintf(body, sizeof body, "%d\n", app_pid);
  if (nt <= 0 || nt >= (int)sizeof tmp || nd <= 0 || nd >= (int)sizeof dst || nb <= 0 || nb >= (int)sizeof body)
    return;
  // O_WRONLY (1) | O_CREAT (0x200) | O_TRUNC (0x400) | O_NOFOLLOW (0x100) | O_CLOEXEC (0x1000000)
  int fd = open(tmp, 1 | 0x200 | 0x400 | 0x100 | 0x1000000, 0600);
  if (fd < 0) return;
  long w = write(fd, body, (unsigned long)nb);
  close(fd);
  if (w != nb || rename(tmp, dst) != 0) unlink(tmp);
}

static void poll_host_launch(void* timer, void* context) {
  (void)timer;
  (void)context;
  if (getppid() != owner) _exit(0);
  // O_RDONLY (0) | O_NONBLOCK (0x4) | O_NOFOLLOW (0x100) | O_CLOEXEC (0x1000000) on Darwin
  // Lives in /Users/darwin/Library/Caches/Apfelkern so the darwin (501) menu process
  // can atomically unlink it before acting.
  static const char req_path[] = "/Users/darwin/Library/Caches/Apfelkern/host-launch";
  int fd = open(req_path, 0 | 0x4 | 0x100 | 0x1000000);
  if (fd < 0) return;
  char buf[320];
  long n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (unlink(req_path) != 0) return;
  if (n <= 0) return;
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
  buf[n] = '\0';

  // Optional prefix: "toggle:<portal_id>:/Applications/..." or "reopen:<portal_id>:/Applications/..."
  int allow_close = 0;
  char portal_id[32];
  portal_id[0] = '\0';
  const char* app_path = buf;
  if ((n > 7 && memcmp(buf, "toggle:", 7) == 0) || (n > 7 && memcmp(buf, "reopen:", 7) == 0)) {
    allow_close = (buf[0] == 't');
    const char* p = buf + 7;
    unsigned k = 0;
    while (*p && *p != ':' && k + 1 < sizeof portal_id) {
      if (*p < '0' || *p > '9') return;
      portal_id[k++] = *p++;
    }
    portal_id[k] = '\0';
    if (*p != ':') return;
    app_path = p + 1;
  }
  long plen = 0;
  while (app_path[plen]) ++plen;
  // Allow only clean /Applications/*.app bundle paths (no traversal).
  if (plen < 19 || memcmp(app_path, "/Applications/", 14) != 0 ||
      memcmp(app_path + plen - 4, ".app", 4) != 0) return;
  for (long i = 0; i + 1 < plen; ++i)
    if (app_path[i] == '.' && app_path[i + 1] == '.') return;

  void* pool = pool_push();
  id bundle_cls = get_class("NSBundle");
  id run_cls = get_class("NSRunningApplication");
  id running = 0;
  if (bundle_cls && run_cls) {
    id bundle = ((id (*)(id, id, id))message)(bundle_cls, sel("bundleWithPath:"), str(app_path));
    id bid = bundle ? send(bundle, "bundleIdentifier") : 0;
    id list = bid ? ((id (*)(id, id, id))message)(run_cls, sel("runningApplicationsWithBundleIdentifier:"), bid) : 0;
    unsigned long cnt = list ? ((unsigned long (*)(id, id))message)(list, sel("count")) : 0;
    if (cnt > 0) running = ((id (*)(id, id, unsigned long))message)(list, sel("objectAtIndex:"), 0);
  }

  if (running) {
    signed char is_active = ((signed char (*)(id, id))message)(running, sel("isActive"));
    signed char is_hidden = ((signed char (*)(id, id))message)(running, sel("isHidden"));
    if (allow_close && is_active && !is_hidden) {
      ((signed char (*)(id, id))message)(running, sel("terminate"));
      dprintf(g_menu_log_fd, "tuxintosh-session: host-launch closed active %s\n", app_path);
      pool_pop(pool);
      return;
    }
    // Running in background or minimized to tray: raise window / reopen from tray & activate.
    int apid = ((int (*)(id, id))message)(running, sel("processIdentifier"));
    if (portal_id[0]) post_portal_start(portal_id, apid);
    ((signed char (*)(id, id))message)(running, sel("unhide"));
    ((signed char (*)(id, id, unsigned long))message)(running, sel("activateWithOptions:"), 2UL);
    dprintf(g_menu_log_fd, "tuxintosh-session: host-launch raised %s (pid=%d portal=%s)\n",
            app_path, apid, portal_id);
    pool_pop(pool);
    return;
  }

  id nsurl = get_class("NSURL");
  id ws_cls = get_class("NSWorkspace");
  if (nsurl && ws_cls) {
    id url = ((id (*)(id, id, id))message)(nsurl, sel("fileURLWithPath:"), str(app_path));
    id ws = send(ws_cls, "sharedWorkspace");
    if (url && ws) {
      id cfg_cls = get_class("NSWorkspaceOpenConfiguration");
      id cfg = cfg_cls ? send(cfg_cls, "configuration") : 0;
      if (cfg) {
        ((void (*)(id, id, signed char))message)(cfg, sel("setActivates:"), 1);
        ((void (*)(id, id, id, id, id))message)(
            ws, sel("openApplicationAtURL:configuration:completionHandler:"), url, cfg, 0);
      } else {
        ((signed char (*)(id, id, id))message)(ws, sel("openURL:"), url);
      }
      dprintf(g_menu_log_fd, "tuxintosh-session: host-launch opened %s\n", app_path);
    }
  }
  pool_pop(pool);
}

static void update(void* timer, void* context) {
  (void)timer;
  (void)context;
  if (getppid() != owner) _exit(0);
  static struct host_radios previous;
  static int was_live = -1;
  struct host_radios state = {0};
  int live = network_status(&state);
  if (live == was_live && (!live || !memcmp(&previous, &state, sizeof state))) return;
  previous = state;
  was_live = live;
  void* pool = pool_push();
  char wlan[96], bt[96], primary[96], title[64], tip[256];
  const char* symbol = 0;
  if (live) {
    if (state.strength < 0) snprintf(wlan, sizeof wlan, "Wi-Fi    %s", display(state.wifi));
    else snprintf(wlan, sizeof wlan, "Wi-Fi    %s · %d%%", display(state.wifi), state.strength);
    if (state.connected >= 0 && !strcmp(state.bluetooth, "on"))
      snprintf(bt, sizeof bt, "Bluetooth    On · %d connected", state.connected);
    else snprintf(bt, sizeof bt, "Bluetooth    %s", display(state.bluetooth));
    snprintf(primary, sizeof primary, "IPv4 route    %s", display(state.route));
    if (!strcmp(state.wifi, "connected")) symbol = "wifi";
    else if (!strcmp(state.wifi, "off")) symbol = "wifi.slash";
    else if (!strcmp(state.wifi, "hotspot")) symbol = "personalhotspot";
    else if (!strcmp(state.wifi, "disconnected")) symbol = "wifi.exclamationmark";
    else symbol = "network";
  }
  id image = 0;
  if (symbol) {
    image = ((id (*)(id, id, id, id))message)(get_class("NSImage"),
              sel("imageWithSystemSymbolName:accessibilityDescription:"), str(symbol), str(wlan));
  }
  if (live) {
    const char* prefix = image ? " Linux  ·  " : "Linux  ·  ";
    if (!strcmp(state.bluetooth, "on") && state.connected >= 0)
      snprintf(title, sizeof title, "%sBT %d", prefix, state.connected);
    else snprintf(title, sizeof title, "%sBT %s", prefix, display(state.bluetooth));
    snprintf(tip, sizeof tip, "Linux connections\n%s\n%s\n%s", wlan, bt, primary);
  }
  set(button, "setImage:", image);
  set(button, "setTitle:", str(live ? title : "Linux ?"));
  // Omit AppKit toolTip on accessory NSStatusBarButton so NSToolTipManager
  // cannot leave a floating tooltip stuck to the pointer across apps.
  set(button, "setAccessibilityLabel:", str(live ? tip : "Linux connection status unavailable"));
  set(wireless, "setTitle:", str(live ? wlan : "Wi-Fi    Status unavailable"));
  set(bluetooth, "setTitle:", str(live ? bt : "Bluetooth    Status unavailable"));
  set(route, "setTitle:", str(live ? primary : "IPv4 route    Status unavailable"));
  pool_pop(pool);
}

int network_menu(void) {
  owner = getppid();
  open_menu_log();
  session_set_log_fd(g_menu_log_fd);
  // The shared loginwindow binary embeds LSBackgroundOnly=true so loginwindow
  // itself never steals frontmost focus on app exit. Promote ONLY this
  // --network-menu child to UIElement (kProcessTransformToUIElementApplication = 4)
  // before initializing AppKit/NSStatusBar.
  void* hi = dlopen("/System/Library/Frameworks/ApplicationServices.framework/Frameworks/HIServices.framework/"
                    "Versions/A/HIServices", 1);
  if (hi) {
    int (*transform)(const unsigned int psn[2], unsigned int state) = dlsym(hi, "TransformProcessType");
    if (transform) {
      const unsigned int cur[2] = {0, 2};  // kCurrentProcess
      int terr = transform(cur, 4u);
      dprintf(g_menu_log_fd, "tuxintosh-session: network-menu TransformProcessType(UIElement) -> %d\n", terr);
    }
  }
  void* objc = dlopen("/usr/lib/libobjc.A.dylib", 1);
  void* appkit = dlopen("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit", 1);
  void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", 1);
  if (!objc || !appkit || !cf) return 1;
  get_class = dlsym(objc, "objc_getClass");
  sel = dlsym(objc, "sel_registerName");
  message = dlsym(objc, "objc_msgSend");
  pool_push = dlsym(objc, "objc_autoreleasePoolPush");
  pool_pop = dlsym(objc, "objc_autoreleasePoolPop");
  double (*now)(void) = dlsym(cf, "CFAbsoluteTimeGetCurrent");
  void* (*loop)(void) = dlsym(cf, "CFRunLoopGetCurrent");
  void* (*create)(void*, double, double, unsigned long, long, void (*)(void*, void*), void*) =
    dlsym(cf, "CFRunLoopTimerCreate");
  void (*add)(void*, void*, void*) = dlsym(cf, "CFRunLoopAddTimer");
  void** modes = dlsym(cf, "kCFRunLoopCommonModes");
  if (!get_class || !sel || !message || !pool_push || !pool_pop || !now || !loop || !create || !add || !modes)
    return 1;
  cf_now = now;
  cf_loop = loop;
  cf_timer_create = create;
  cf_add_timer = add;
  cf_common_modes = *modes;
  void* pool = pool_push();
  id app = send(get_class("NSApplication"), "sharedApplication");
  if (!app) return 1;
  // NSApplicationActivationPolicyAccessory: no Dock tile and no normal window.
  ((signed char (*)(id, id, long))message)(app, sel("setActivationPolicy:"), 1);
  register_focus_observers();
  id bar = send(get_class("NSStatusBar"), "systemStatusBar");
  id status = bar ? ((id (*)(id, id, double))message)(bar, sel("statusItemWithLength:"), -1.0) : 0;
  button = status ? send(status, "button") : 0;
  id menu = send(get_class("NSMenu"), "new");
  if (!status || !button || !menu) return 1;
  // NSImageLeft. The textual Bluetooth count remains visible next to the symbol.
  ((void (*)(id, id, unsigned long))message)(button, sel("setImagePosition:"), 2);
  disable(menu, "setAutoenablesItems:");
  row(menu, "Managed by Linux");
  set(menu, "addItem:", send(get_class("NSMenuItem"), "separatorItem"));
  wireless = row(menu, "Wi-Fi");
  bluetooth = row(menu, "Bluetooth");
  route = row(menu, "IPv4 route");
  set(status, "setMenu:", menu);
  update(0, 0);
  void* timer = create(0, now() + 2, 2, 0, 0, update, 0);
  if (!timer) return 1;
  add(loop(), timer, *modes);
  void* launch_timer = create(0, now() + 0.2, 0.15, 0, 0, poll_host_launch, 0);
  if (launch_timer) add(loop(), launch_timer, *modes);
  // Register Finder in LaunchServices' foreground MRU stack once Aqua & Finder are up,
  // and pre-warm this process's cached Finder PSN so SkyLight death callbacks are < 0.2 ms.
  prewarm_finder_cache();
  activate_finder_appkit();
  dprintf(g_menu_log_fd, "tuxintosh-session: network-menu ready and activated Finder via AppKit\n");
  dprintf(2, "tuxintosh-session: network: Linux connections menu ready\n");
  ((void (*)(id, id))message)(app, sel("run"));
  pool_pop(pool);
  return 0;
}
