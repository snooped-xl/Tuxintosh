// SPDX-License-Identifier: GPL-3.0-or-later

// tuxintosh-session: opens the graphical session of one user, in the place of loginwindow.
//
// The loginwindow of macOS for Intel Macs is stored encrypted, and Tuxintosh does not decrypt
// it. This program does the part of its work that the desktop needs, with no login
// window: it runs as launchd's job com.apple.loginwindow (fwprep puts it there), because
// launchd lets only that job turn its domain into a user's login.
//
//   1. A new audit session for the user, with access to the graphics and the console. It
//      does not have the flag of the initial session. The Security framework reads that
//      flag as "the session of root", and iconservicesagent then refuses each client: the
//      Finder and the Dock get no icon, and the Finder waits for icons without end.
//   2. load_launchd_jobs_at_loginwindow_prompt: launchd makes the LoginWindow domain.
//   3. create_and_switch_to_per_session_launchd, as the user: launchd turns that domain
//      into the user's login (gui/UID), with the session type Aqua, and loads its agents.
//   4. SLSSetLoginwindowConnection: the window server takes the caller's audit session as
//      the one of its session. Until then it turns every program of the user away.
//   5. SLSSetLoginName: the window server marks its session as logged in. Before that it
//      shows no window of an application.
//   6. The application check-in (_RegisterApplication of HIServices), as the user root. The
//      window server takes the LaunchServices session of its session from this check-in.
//      It accepts it from a program with the name loginwindow only, so fwprep installs
//      this program under that name. Without it the window server has no front
//      application, and it shows no window of the normal level and no menu bar.
//      Still as root, it gives configd the address and the DNS servers of the host
//      (network.c). Without them no name resolves in the guest.
//   7. SLSPersistenceWillLaunchASNsWithCompletionHandler: talagentd, which restores the
//      windows of the last session, lets the applications finish their start.
//   8. SecKeychainLogin: the user gets a login keychain, and it is unlocked.
//      It also starts itself a second time for the clipboard (clipboard.c).
//   9. It asks launchd to start the desktop's agents: the Dock, the Finder, the wallpaper.
//      It then puts the Finder in front. Without that, the first agent that asks is the
//      front application, and the Finder has no menu bar.
//      Their jobs wait for a first demand, which loginwindow gives.
//  10. It stays, as the session's owner. launchd starts it again if it ends.
//
// No header of Apple's is used. The two launchd functions are private interfaces of
// libSystem (liblaunch): their names are in its symbol table, and their prototypes are as
// in the launchd that Apple published under the Apache License 2.0 (launchd-842,
// liblaunch/bootstrap_priv.h and vproc_priv.h). The audit structure is the one of
// OpenBSM's <bsm/audit.h> (BSD license), in Darwin's layout. The two functions of SkyLight
// are private too: their names are in its symbol table, and both take and give an int.
//
// The window server accepts a login program by two marks, which this program has as
// loginwindow has them: a section __CGPreLoginApp,__cgpreloginapp (a program that may
// connect before a user is logged in), and the entitlement
// com.apple.private.SkyLight.loginwindow in its signature (scripts/sign-entitlements.py).

#include "network.h"
extern int open(const char*, int, ...);
extern int close(int);
extern long pread(int, void*, unsigned long, long long);
extern int memcmp(const void*, const void*, unsigned long);
#include "protected_image.h"
#ifdef TUX_DUAL_LOGIN
#include "display_layout.h"
#endif

typedef unsigned int u32;
typedef unsigned long long u64;

struct passwd {
  char* pw_name;
  char* pw_passwd;
  u32 pw_uid;
  u32 pw_gid;
  long pw_change;
  char* pw_class;
  char* pw_gecos;
  char* pw_dir;
  char* pw_shell;
  long pw_expire;
};

// auditinfo_addr: 48 bytes.
struct audit_info {
  u32 auid;
  u32 mask_success, mask_failure;
  u32 term_port, term_type, term_addr[4];
  int asid;
  u64 flags;
};

enum {
  kAssignAsid = -1,           // AU_ASSIGN_ASID
  kSessionIsInitial = 0x1,    // AU_SESSION_FLAG_IS_INITIAL (not set: see step 1 above)
  kSessionGraphics = 0x10,    // AU_SESSION_FLAG_HAS_GRAPHIC_ACCESS
  kSessionTTY = 0x20,         // AU_SESSION_FLAG_HAS_TTY
  kSessionConsole = 0x2000,   // AU_SESSION_FLAG_HAS_CONSOLE_ACCESS
  kSessionAuthenticated = 0x4000,  // AU_SESSION_FLAG_HAS_AUTHENTICATED
};

extern struct passwd* getpwnam(const char*);
extern int setaudit_addr(const struct audit_info*, int);
extern int seteuid(u32);
extern int setreuid(u32 real, u32 effective);
extern u32 geteuid(void);
extern int getppid(void);
extern int usleep(u32);
extern int sysctlbyname(const char*, void*, unsigned long*, const void*, unsigned long);
extern int pause(void);
extern int dprintf(int, const char*, ...);
extern int* __error(void);
extern char* strerror(int);
extern unsigned sleep(unsigned);
extern int fork(void);
extern int execv(const char*, char* const*);
extern int waitpid(int, int*, int);
extern void _exit(int);
extern int snprintf(char*, unsigned long, const char*, ...);
extern int SLSMainConnectionID(void);
extern int SLSSetLoginwindowConnection(int connection);
extern int SLSSetLoginName(int connection, const char* user);
extern void* dlopen(const char* path, int mode);
extern void* dlsym(void* image, const char* name);
// The list is a CFArray of the applications (LaunchServices ASNs) that the login program
// starts again, or null for none. The block runs when the applications are ready or the
// time, in seconds, is over.
extern void SLSPersistenceWillLaunchASNsWithCompletionHandler(int connection, const void* applications,
                                                              void (^done)(void), double timeout);
// For the report: these follow the long-known CGS calls of the same names. A rectangle is
// four doubles (x, y, width, height).
extern u32 SLMainDisplayID(void);
extern unsigned long SLDisplayPixelsWide(u32 display);
extern unsigned long SLDisplayPixelsHigh(u32 display);
extern int SLDisplayIsOnline(u32 display);
extern int SLDisplayIsAsleep(u32 display);
extern int SLSGetWindowCount(int connection, int owner, int* count);
extern int SLSGetOnScreenWindowCount(int connection, int owner, int* count);
extern void* SLSCopyManagedDisplaySpaces(int connection);  // a CFArray, owned by the caller
extern unsigned long long SLSGetActiveSpace(int connection);
extern void CFShow(const void* object);  // CoreFoundation: writes a description to stderr
extern void CFRelease(const void* object);
extern int SLSGetWindowList(int connection, int owner, int capacity, int* list, int* count);
extern int SLSWindowIsOrderedIn(int connection, int window, unsigned char* shown);
extern int SLSGetScreenRectForWindow(int connection, int window, double rect[4]);
extern int SLSGetWindowLevel(int connection, int window, int* level);
extern int SLSGetWindowOwner(int connection, int window, int* owner);
extern int SLSConnectionGetPID(int connection, int* pid);
extern int SLSGetWindowAlpha(int connection, int window, float* alpha);
// A serial number names an application: two words, high and low.
extern int SLPSGetFrontProcess(u32 serial[2]);
extern int SLSGetConnectionIDForPSN(int connection, const u32 serial[2], int* owner);
extern int SLSGetConnectionPSN(int connection, u32 serial[2]);
extern int SLPSSetFrontProcess(const u32 serial[2]);
extern void load_launchd_jobs_at_loginwindow_prompt(int flags, ...);
extern int create_and_switch_to_per_session_launchd(const char* login, int flags, ...);

__attribute__((used, section("__CGPreLoginApp,__cgpreloginapp"))) static const char kPreLoginApp[8] = "apfel";

static int fail(const char* what) {
  dprintf(2, "tuxintosh-session: %s: %s\n", what, strerror(*__error()));
  // launchd starts the job again at once: do not make that a busy loop.
  sleep(10);
  return 1;
}

// Asks launchd to start one agent of the user's login, with launchctl.
// What the window server holds, for the log: the display and each window, with its owner
// and whether it is on screen.
static void report(void) {
  int cid = SLSMainConnectionID(), all = 0, shown = 0, list[64], n = 0;
  u32 display = SLMainDisplayID();
  SLSGetWindowCount(cid, 0, &all);
  SLSGetOnScreenWindowCount(cid, 0, &shown);
  dprintf(2, "tuxintosh-session: display %#x %lux%lu online %d asleep %d, %d windows, %d on screen\n", display,
          SLDisplayPixelsWide(display), SLDisplayPixelsHigh(display), SLDisplayIsOnline(display),
          SLDisplayIsAsleep(display), all, shown);
  void* spaces = SLSCopyManagedDisplaySpaces(cid);
  dprintf(2, "tuxintosh-session: active space %llu, spaces of the displays:\n", SLSGetActiveSpace(cid));
  if (spaces) {
    CFShow(spaces);
    CFRelease(spaces);
  }
  u32 front[2] = {0, 0};
  int front_owner = 0, front_pid = 0;
  int no_front = SLPSGetFrontProcess(front);
  if (!no_front && !SLSGetConnectionIDForPSN(cid, front, &front_owner)) SLSConnectionGetPID(front_owner, &front_pid);
  dprintf(2, "tuxintosh-session: front application %#x-%#x pid %d (error %d)\n", front[0], front[1], front_pid, no_front);
  if (SLSGetWindowList(cid, 0, 64, list, &n)) return;
  for (int i = 0; i < n && i < 64; ++i) {
    double r[4] = {0, 0, 0, 0};
    int level = 0, owner = 0, pid = 0;
    float alpha = 0;
    unsigned char on = 0;
    SLSWindowIsOrderedIn(cid, list[i], &on);
    SLSGetScreenRectForWindow(cid, list[i], r);
    SLSGetWindowLevel(cid, list[i], &level);
    SLSGetWindowAlpha(cid, list[i], &alpha);
    if (!SLSGetWindowOwner(cid, list[i], &owner)) SLSConnectionGetPID(owner, &pid);
    dprintf(2, "tuxintosh-session:   window %d pid %d %s level %d alpha %.2f at %.0f,%.0f size %.0fx%.0f\n", list[i], pid,
            on ? "on screen" : "hidden", level, alpha, r[0], r[1], r[2], r[3]);
  }
}

// Puts the Finder in front. The window server has no front application at the login, so it
// lets the first agent that asks take the place (TextInputMenuAgent), and the Finder then
// has no menu bar and no active window. The Finder is the owner of the window with the
// icons of the desktop, which has a level of its own.
static int finder_to_front(void) {
  enum { kDesktopIconLevel = -2147483603 };
  int cid = SLSMainConnectionID(), list[64], n = 0;
  if (SLSGetWindowList(cid, 0, 64, list, &n)) return 0;
  for (int i = 0; i < n && i < 64; ++i) {
    int level = 0, owner = 0;
    u32 serial[2] = {0, 0};
    if (SLSGetWindowLevel(cid, list[i], &level) || level != kDesktopIconLevel) continue;
    if (SLSGetWindowOwner(cid, list[i], &owner) || SLSGetConnectionPSN(owner, serial)) continue;
    int error = SLPSSetFrontProcess(serial);
    dprintf(2, "tuxintosh-session: the Finder (%#x-%#x) goes to the front (error %d)\n", serial[0], serial[1], error);
    return 1;
  }
  return 0;
}

// CoreFoundation / HIServices helpers resolved via dlsym to distinguish a
// regular menu-bar application from a menu-less LSUIElement / background agent.
struct psn_info_api {
  int ready;
  void* (*copy_dict)(const u32 psn[2], u32 mask);
  const void* (*dict_get)(const void* dict, const void* key);
  void* (*str_new)(const void* alloc, const char* cstr, u32 encoding);
  unsigned long (*type_id)(const void* obj);
  unsigned long (*bool_type)(void);
  unsigned char (*bool_val)(const void* obj);
  unsigned long (*num_type)(void);
  unsigned char (*num_val)(const void* num, long type, void* out);
  unsigned long (*str_type)(void);
  unsigned char (*str_cstr)(const void* str, char* buf, long max_len, u32 encoding);
  void* key_ui_element;
  void* key_background;
};

static struct psn_info_api g_psn_api;

static void init_psn_api(void) {
  if (g_psn_api.ready) return;
  g_psn_api.ready = 1;
  void* hi = dlopen("/System/Library/Frameworks/ApplicationServices.framework/Frameworks/HIServices.framework/"
                    "Versions/A/HIServices", 1);
  void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", 1);
  if (!hi || !cf) return;
  g_psn_api.copy_dict = dlsym(hi, "ProcessInformationCopyDictionary");
  g_psn_api.dict_get = dlsym(cf, "CFDictionaryGetValue");
  g_psn_api.str_new = dlsym(cf, "CFStringCreateWithCString");
  g_psn_api.type_id = dlsym(cf, "CFGetTypeID");
  g_psn_api.bool_type = dlsym(cf, "CFBooleanGetTypeID");
  g_psn_api.bool_val = dlsym(cf, "CFBooleanGetValue");
  g_psn_api.num_type = dlsym(cf, "CFNumberGetTypeID");
  g_psn_api.num_val = dlsym(cf, "CFNumberGetValue");
  g_psn_api.str_type = dlsym(cf, "CFStringGetTypeID");
  g_psn_api.str_cstr = dlsym(cf, "CFStringGetCString");
  if (g_psn_api.str_new) {
    // kCFStringEncodingUTF8 = 0x08000100
    g_psn_api.key_ui_element = g_psn_api.str_new(0, "LSUIElement", 0x08000100u);
    g_psn_api.key_background = g_psn_api.str_new(0, "LSBackgroundOnly", 0x08000100u);
  }
}

static int cf_truthy(const void* val) {
  if (!val || !g_psn_api.type_id) return 0;
  unsigned long tid = g_psn_api.type_id(val);
  if (g_psn_api.bool_type && g_psn_api.bool_val && tid == g_psn_api.bool_type())
    return g_psn_api.bool_val(val) != 0;
  if (g_psn_api.num_type && g_psn_api.num_val && tid == g_psn_api.num_type()) {
    int n = 0;
    // kCFNumberIntType = 9
    return g_psn_api.num_val(val, 9, &n) && n != 0;
  }
  if (g_psn_api.str_type && g_psn_api.str_cstr && tid == g_psn_api.str_type()) {
    char buf[8] = {0};
    if (!g_psn_api.str_cstr(val, buf, (long)sizeof buf, 0x08000100u)) return 0;
    return buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y';
  }
  return 0;
}

static int psn_is_agent(const u32 psn[2]) {
  init_psn_api();
  if (!g_psn_api.copy_dict || !g_psn_api.dict_get) return 0;
  // kProcessDictionaryIncludeAllInformationMask = 0xffffffff
  void* info = g_psn_api.copy_dict(psn, 0xffffffffu);
  if (!info) return 0;
  int agent = (g_psn_api.key_ui_element && cf_truthy(g_psn_api.dict_get(info, g_psn_api.key_ui_element))) ||
              (g_psn_api.key_background && cf_truthy(g_psn_api.dict_get(info, g_psn_api.key_background)));
  CFRelease(info);
  return agent;
}

static int pid_has_visible_normal_window(int cid, int target_pid) {
  int list[64], n = 0;
  if (SLSGetWindowList(cid, 0, 64, list, &n)) return 0;
  for (int i = 0; i < n && i < 64; ++i) {
    unsigned char on = 0;
    int level = 0, owner = 0, pid = 0;
    float alpha = 0;
    double r[4] = {0, 0, 0, 0};
    if (SLSWindowIsOrderedIn(cid, list[i], &on) || !on) continue;
    if (SLSGetWindowOwner(cid, list[i], &owner) || SLSConnectionGetPID(owner, &pid) || pid != target_pid) continue;
    if (SLSGetWindowLevel(cid, list[i], &level) || level < 0 || level >= 24) continue;
    if (SLSGetWindowAlpha(cid, list[i], &alpha) || alpha <= 0.01f) continue;
    if (SLSGetScreenRectForWindow(cid, list[i], r) || r[2] < 32.0 || r[3] < 32.0) continue;
    return 1;
  }
  return 0;
}

// When the last foreground application exits (for example System Settings),
// WindowServer in this guest can be left with no valid front app or hand the
// front slot to a menu-less agent, causing the top menu bar to disappear until
// Finder's desktop window is clicked. Restore Finder to the front without
// disturbing regular apps or agents showing an interactive window.
static void ensure_front_application(const u32 self_psn[2]) {
  static u32 last_front[2] = {0, 0};
  static int last_is_agent = 0;
  int cid = SLSMainConnectionID();
  u32 front[2] = {0, 0};
  int front_owner = 0, front_pid = 0;
  if (SLPSGetFrontProcess(front) || (!front[0] && !front[1]) ||
      (front[0] == self_psn[0] && front[1] == self_psn[1]) ||
      SLSGetConnectionIDForPSN(cid, front, &front_owner) ||
      SLSConnectionGetPID(front_owner, &front_pid) || front_pid <= 0) {
    last_front[0] = last_front[1] = 0;
    last_is_agent = 0;
    finder_to_front();
    return;
  }
  if (front[0] != last_front[0] || front[1] != last_front[1]) {
    last_front[0] = front[0];
    last_front[1] = front[1];
    last_is_agent = psn_is_agent(front);
  }
  if (last_is_agent && !pid_has_visible_normal_window(cid, front_pid)) {
    last_front[0] = last_front[1] = 0;
    last_is_agent = 0;
    finder_to_front();
  }
}

// Opens the login keychain of the user, as loginwindow does with the password of the login.
// SecKeychainLogin of the Security framework makes the keychain if the user has none, makes
// it the default one and unlocks it. Without it the user has no keychain, and a program
// that stores a password or a bookmark shows the dialog "Keychain Not Found". fwprep gives
// the user a password that is the same as the name (tools/fwprep/macos.go), and there is
// no login window to ask for another one. The caller is the user by now.
static void login_keychain(const char* user) {
  void* security = dlopen("/System/Library/Frameworks/Security.framework/Versions/A/Security", 1);
  int (*login)(u32 name_length, const char* name, u32 password_length, const void* password) =
      security ? dlsym(security, "SecKeychainLogin") : 0;
  u32 length = 0;
  while (user[length]) ++length;
  int error = login ? login(length, user, length, user) : -1;
  if (error) dprintf(2, "tuxintosh-session: the login keychain did not open (error %d)\n", error);
  else dprintf(2, "tuxintosh-session: the login keychain is open\n");
}

static void kickstart(u32 uid, const char* label) {
  char target[160];
  snprintf(target, sizeof target, "gui/%u/%s", uid, label);
  int pid = fork();
  if (pid == 0) {
    char* const args[] = {"launchctl", "kickstart", target, (char*)0};
    execv("/bin/launchctl", args);
    _exit(127);
  }
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
    dprintf(2, "tuxintosh-session: launchd did not start %s (status %#x)\n", target, status);
}

// Tuxintosh: fwprep leaves the Media Services agent out of LaunchAgents.
// Register the installed job in the user domain for this session only. The
// store needs its XPC service even for an anonymous catalogue request. Never
// edit Apple's definition, enable push notifications or initiate a login.
static void store_services(u32 uid) {
  char target[64];
  snprintf(target, sizeof target, "gui/%u", uid);
  int pid = fork();
  if (pid == 0) {
    char* const args[] = {"launchctl", "bootstrap", target,
                          "/System/Library/LaunchAgents.orig/com.apple.amsaccountsd.plist", (char*)0};
    execv("/bin/launchctl", args);
    _exit(127);
  }
  int status = 0;
  if (pid > 0) waitpid(pid, &status, 0);
  kickstart(uid, "com.apple.appstorecomponentsd");
  kickstart(uid, "com.apple.appstoreagent");
}

// The clipboard loop (clipboard.c), for the process that this program starts with
// --clipboard HOME.
extern int clipboard_run(const char* home);

static int same(const char* a, const char* b) {
  while (*a && *a == *b) ++a, ++b;
  return *a == *b;
}

// Starts this program a second time for the clipboard. It is a process of its own, because
// it loads AppKit, which the session's owner does not need.
static void start_clipboard(const char* self, const char* home) {
  int pid = fork();
  if (pid != 0) return;
  char* const args[] = {(char*)self, "--clipboard", (char*)home, (char*)0};
  execv(self, args);
  _exit(127);
}

// Tuxintosh: register the Linux application bundles with LaunchServices and
// import their metadata into Spotlight. The helper logs to
// /Users/darwin/Library/Logs/Tuxintosh/linux-apps.log and waits for its own
// startup delay, so the login session continues immediately.
static void start_linux_apps(void) {
  int pid = fork();
  if (pid != 0) return;
  char* const args[] = {"sh", "/Library/Application Support/Apfelkern/linux-apps-setup.sh", (char*)0};
  execv("/bin/sh", args);
  _exit(127);
}

// Tuxintosh: register Tuxintosh Disk Image Opener as the default .dmg viewer
// when installed so double-clicking any .dmg in Finder works immediately
// instead of failing with macOS DiskImageMounter error 153.
// Only retries if LaunchServices itself has not initialized yet (exit 3 or 4,
// before LSSetDefaultRoleHandlerForContentType is called); once requested
// (exit 0 or 7), stop immediately so macOS never opens duplicate prompts.
static void register_disk_opener(void) {
  static const char opener[] =
      "/Applications/Tuxintosh Disk Image Opener.app/Contents/MacOS/TuxintoshDiskImageOpener";
  int pid = fork();
  if (pid != 0) return;
  sleep(3);
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (attempt > 0) sleep(5);
    int child = fork();
    if (child == 0) {
      char* const args[] = {(char*)opener, "--register", (char*)0};
      execv(opener, args);
      _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) _exit(0);
    int code = (status & 0x7f) == 0 ? ((status >> 8) & 0xff) : -1;
    // Retry ONLY if LSRegisterURL failed (3) or UTType was not ready yet (4).
    if (code != 3 && code != 4) _exit(0);
  }
  _exit(0);
}

// Tuxintosh: a missing private sysctl means an older kernel or a boot
// without a scratch directory. Leave the login unchanged in either case.
static int host_halt_requested(void) {
  int flag = 0;
  unsigned long size = sizeof flag;
  if (sysctlbyname("kern.apfelkern_halt_requested", &flag, &size, 0, 0) != 0 ||
      size != sizeof flag || (flag != 0 && flag != 1)) return -1;
  return flag;
}

static int monitor_shutdown(void) {
  int parent = getppid();
  if (parent <= 1 || geteuid() != 0) return 0;
  while (getppid() == parent) {
    int flag = host_halt_requested();
    if (flag < 0) return 0;
    if (flag == 1) {
      if (getppid() != parent) return 0;
      char* const args[] = {"launchctl", "reboot", "halt", (char*)0};
      dprintf(2, "tuxintosh-session: requesting shutdown from launchd\n");
      execv("/bin/launchctl", args);
      dprintf(2, "tuxintosh-session: cannot start launchctl for shutdown\n");
      return 127;
    }
    usleep(250000);
  }
  return 0;
}

// Keep the guest-root monitors and the unprivileged AppKit menu separate.
// None of these processes takes commands from an interactive client.
static int start_session_child(const char* self, const char* mode) {
  int pid = fork();
  if (pid < 0) dprintf(2, "tuxintosh-session: could not start %s\n", mode);
  if (pid != 0) return pid;
  char* const args[] = {(char*)self, (char*)mode, (char*)0};
  execv(self, args);
  _exit(127);
  return -1;
}

// Tuxintosh: configd tracks the signed-in console user independently of
// launchd and SkyLight. Publish the account that opened this session, as
// loginwindow does. System Information uses this to associate active displays
// with their GPU. This is session state, not a change to the user account.
static void publish_console_user(const char* user, u32 uid, u32 gid) {
  void* sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration", 1);
  unsigned char (*set_user)(void*, const char*, u32, u32) = sc ? dlsym(sc, "SCDynamicStoreSetConsoleUser") : 0;
  if (!set_user || !set_user(0, user, uid, gid))
    dprintf(2, "tuxintosh-session: could not publish the console user to configd\n");
}

int main(int argc, char** argv) {
#ifdef TUX_DUAL_LOGIN
  if (argc == 2 && same(argv[1], "--arrange-displays")) return arrange_displays();
#endif
  if (argc == 2 && same(argv[1], "--shutdown-monitor")) return monitor_shutdown();
  if (argc == 2 && same(argv[1], "--connections")) return network_print();
  if (argc == 2 && same(argv[1], "--network-monitor")) return network_monitor(0);
  if (argc == 2 && same(argv[1], "--boot-dns")) return network_monitor(1);
  if (argc == 2 && same(argv[1], "--network-menu")) return network_menu();
  if (argc > 2 && same(argv[1], "--clipboard")) {
    // Only the desktop launcher creates this session marker. Recovery
    // boots and builds without the optional UI retain the text bridge.
    char marker[1200];
    int len = snprintf(marker, sizeof marker, "%s/Library/Caches/Apfelkern/TuxBridge/active", argv[2]);
    if (len > 0 && (unsigned)len < sizeof marker) {
      int fd = open(marker, 0);
      if (fd >= 0) {
        close(fd);
        char* const args[] = {"/Library/Application Support/Apfelkern/TuxBridge", argv[2], (char*)0};
        execv(args[0], args);
      }
    }
    return clipboard_run(argv[2]);
  }
  // launchd gives loginwindow the argument "console". The user is the second one.
  const char* user = argc > 2 ? argv[2] : "darwin";
  struct passwd* pw = getpwnam(user);
  if (!pw) {
    dprintf(2, "tuxintosh-session: no user %s\n", user);
    sleep(10);
    return 1;
  }
  u32 uid = pw->pw_uid, gid = pw->pw_gid;

  struct audit_info info = {0};
  info.auid = uid;
  info.mask_success = info.mask_failure = 0xffffffffu;
  info.term_type = 4;  // AU_IPv4
  info.asid = kAssignAsid;
  info.flags = kSessionGraphics | kSessionTTY | kSessionConsole | kSessionAuthenticated;
  if (setaudit_addr(&info, sizeof info) != 0) return fail("setaudit_addr");

  load_launchd_jobs_at_loginwindow_prompt(0, (void*)0);

  // launchd takes the user of the login from the caller.
  if (seteuid(uid) != 0) return fail("seteuid");
  int pid = create_and_switch_to_per_session_launchd(user, 0, (void*)0);
  if (seteuid(0) != 0) return fail("seteuid back");
  if (pid < 0) {
    dprintf(2, "tuxintosh-session: launchd did not make the login of %s\n", user);
    sleep(10);
    return 1;
  }
  dprintf(2, "tuxintosh-session: the session of %s (uid %u) is open\n", user, uid);
  int error = SLSSetLoginwindowConnection(SLSMainConnectionID());
  if (error) dprintf(2, "tuxintosh-session: the window server did not take the session (error %d)\n", error);
  // The window server shows no window of an application before it has the user's name.
  error = SLSSetLoginName(SLSMainConnectionID(), user);
  if (error) dprintf(2, "tuxintosh-session: the window server did not take the login name (error %d)\n", error);
  // The window server takes the LaunchServices session of its session from the check-in of
  // an application of the user root with the name loginwindow. Without it the window
  // server has no front application ("no valid LS session yet"), and it shows no window
  // of the normal level.
  // SkyLight finds the function of HIServices in the same way, by its name. The function
  // takes a dictionary (none here) and gives the serial number of the process.
  error = -1;
  void* services = dlopen("/System/Library/Frameworks/ApplicationServices.framework/Frameworks/HIServices.framework/"
                          "Versions/A/HIServices", 1);
  int (*check_in)(const void* info, u32 serial[2]) = services ? dlsym(services, "_RegisterApplication") : 0;
  u32 serial[2] = {0, 0};
  if (check_in) error = check_in(0, serial);
  if (error) dprintf(2, "tuxintosh-session: the application check-in failed (error %d)\n", error);
  else dprintf(2, "tuxintosh-session: checked in as application %#x-%#x\n", serial[0], serial[1]);
  publish_console_user(user, uid, gid);
  // Tuxintosh: the shutdown monitor needs the guest's root credentials and
  // must work even when there is no host network or no menu bar yet.
  if (host_halt_requested() >= 0) start_session_child(argv[0], "--shutdown-monitor");
  int live_network = network_publish();
  if (live_network) start_session_child(argv[0], live_network == kBootStub ? "--boot-dns" : "--network-monitor");
  // talagentd keeps every application waiting in its start ("Blocking app contact") until
  // the login program says which applications it starts again. None here. SkyLight sends
  // that to the launchd domain of the caller's user ID. So from here on the real and the
  // effective user ID are the user's, as loginwindow's are after a login. The saved one
  // stays 0.
  // The session and the helpers it starts need the login user's primary group.
  // The privileged shutdown and network monitors were already forked above.
  extern int setgid(u32);
  if (setgid(gid) != 0) return fail("setgid");
  if (setreuid(uid, 0) != 0 || seteuid(uid) != 0) return fail("setreuid");
  SLSPersistenceWillLaunchASNsWithCompletionHandler(SLSMainConnectionID(), 0, ^{}, 10.0);
  login_keychain(user);
#ifdef TUX_DUAL_LOGIN
  // Run the session-only layout change as the login user, off the startup path.
  int layout_child = start_session_child(argv[0], "--arrange-displays");
#endif
  static const char* const kDesktop[] = {"com.apple.Dock.agent", "com.apple.Finder", "com.apple.wallpaper.agent"};
  for (unsigned i = 0; i < sizeof kDesktop / sizeof kDesktop[0]; ++i) kickstart(uid, kDesktop[i]);
  start_clipboard(argv[0], pw->pw_dir);
  if (live_network == kLiveHost) start_session_child(argv[0], "--network-menu");
  int waited = 0;
  for (; waited < 30 && !finder_to_front(); ++waited) sleep(1);
  // Tuxintosh: let the ordinary Spotlight agent register after Finder.
  // A subsequent open event can then bring its search panel forward.
  kickstart(uid, "com.apple.Spotlight");
  // The Apple capture service is hidden until SystemUIServer checks in.
  // Its job restarts after the first demand. Avoid triggering an endless
  // crash loop on firmware whose Intel executable cannot run here.
  int ui = open("/System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer", 0);
  int protected_ui = ui >= 0 && protected_intel_text(ui);
  if (ui >= 0) close(ui);
  if (protected_ui) dprintf(2, "tuxintosh-session: skipping protected SystemUIServer at login\n");
  else kickstart(uid, "com.apple.SystemUIServer.agent");
  // Tuxintosh: make the Linux application bundles visible to LaunchServices and Spotlight.
  start_linux_apps();
  register_disk_opener();
  // Tuxintosh: the Intel setup removes launch triggers. Bring up the two
  // catalogue services after Finder so that the first App Store request
  // has a live XPC endpoint. No sign-in or Store transaction is performed.
  if (live_network == kLiveHost) store_services(uid);
  // The desktop needs some time to draw. Two reports go to the log, while
  // keeping Finder in front if the last foreground app exits and leaves no
  // menu-bar owner.
  int elapsed_ms = waited * 1000;
  int reported = 0;
  for (;;) {
    usleep(500000);
#ifdef TUX_DUAL_LOGIN
    if (layout_child > 0) {
      int status;
      if (waitpid(layout_child, &status, 1 /* WNOHANG */) == layout_child) layout_child = -1;
    }
#endif
    if (reported < 2) {
      elapsed_ms += 500;
      if (reported == 0 && elapsed_ms >= 30000) {
        report();
        reported = 1;
      } else if (reported == 1 && elapsed_ms >= 60000) {
        report();
        reported = 2;
      }
    }
    ensure_front_application(serial);
  }
}
