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

static id (*get_class)(const char*);
static id (*sel)(const char*);
static void* message;
static void* (*pool_push)(void);
static void (*pool_pop)(void*);
static id button, wireless, bluetooth, route;
static int owner;

static id send(id to, const char* name) {
  return ((id (*)(id, id))message)(to, sel(name));
}
static id str(const char* text) {
  return ((id (*)(id, id, const char*))message)(get_class("NSString"), sel("stringWithUTF8String:"), text);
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
  set(button, "setToolTip:", str(live ? tip : "Linux connection status unavailable"));
  set(wireless, "setTitle:", str(live ? wlan : "Wi-Fi    Status unavailable"));
  set(bluetooth, "setTitle:", str(live ? bt : "Bluetooth    Status unavailable"));
  set(route, "setTitle:", str(live ? primary : "IPv4 route    Status unavailable"));
  pool_pop(pool);
}

int network_menu(void) {
  owner = getppid();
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
  void* pool = pool_push();
  id app = send(get_class("NSApplication"), "sharedApplication");
  // NSApplicationActivationPolicyAccessory: no Dock tile and no normal window.
  ((signed char (*)(id, id, long))message)(app, sel("setActivationPolicy:"), 1);
  id bar = send(get_class("NSStatusBar"), "systemStatusBar");
  id status = ((id (*)(id, id, double))message)(bar, sel("statusItemWithLength:"), -1.0);
  button = send(status, "button");
  id menu = send(get_class("NSMenu"), "new");
  if (!app || !button || !menu) return 1;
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
  dprintf(2, "apfelkern-session: network: Linux connections menu ready\n");
  ((void (*)(id, id))message)(app, sel("run"));
  pool_pop(pool);
  return 0;
}
