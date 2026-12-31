// SPDX-License-Identifier: GPL-3.0-or-later
// Freestanding (no MacOSX.sdk) read-only hdiutil client for Apfelkern.
// Mirrors guest/disk-opener/DiskImageCLI.m.
#include "queue_nosdk.h"

extern void* OBJC_CLASS_$_NSFileManager;

typedef enum { Attach, Detach, Info } Operation;

static int fail(id message) {
  const char* s = nsutf8(message);
  fprintf(__stderrp, "hdiutil: %s\n", s ? s : "error");
  return 1;
}

static int usage(void) {
  fprintf(__stderrp,
          "Usage: hdiutil attach [-readonly] [-nobrowse] [-noverify] [-noautoopen]\n"
          "                       [-mountpoint /Volumes/name] [-plist] [-quiet] image.dmg\n"
          "       hdiutil detach [-force] [-plist] [-quiet] /Volumes/name | /dev/diskN\n"
          "       hdiutil info [-plist] [-quiet]\n");
  return 2;
}

static id request(id payload, u32 seconds) {
  int dir = queueFD();
  if (dir < 0) return nsstr("ERR\nThe Apfelkern disk image service is unavailable.");
  id token = uniqueID();
  if (!submit(dir, token, payload)) {
    close(dir);
    return nsstr("ERR\nCould not submit the disk image request.");
  }
  id reply = 0;
  double deadline = CFAbsoluteTimeGetCurrent() + (double)seconds;
  for (u32 i = 0; i <= seconds * 10; ++i) {
    void* pool = objc_autoreleasePoolPush();
    reply = readReply(dir, token);
    if (reply) objc_retain(reply);
    objc_autoreleasePoolPop(pool);
    if (reply || CFAbsoluteTimeGetCurrent() >= deadline) break;
    usleep(100000);
  }
  if (!reply) {
    const char* req = nsutf8(ns_append(token, ".request"));
    if (req) unlinkat(dir, req, 0);
    reply = readReply(dir, token);
  } else {
    reply = msg0(reply, "autorelease");
  }
  close(dir);
  return reply ? reply : nsstr("ERR\nThe disk image service timed out. Check hdiutil info before retrying.");
}

static BOOL stringField(id value) {
  return ns_is_kind(value, "NSString") && validField(value);
}

static id dict_get(id dict, const char* key) {
  return msg1(dict, "objectForKey:", nsstr(key));
}

static BOOL renderEntities(id image, id out) {
  id entities = dict_get(image, "system-entities");
  if (!ns_is_kind(entities, "NSArray")) return NO;
  usize count = msg_ul(entities, "count");
  if (!count) return NO;
  for (usize i = 0; i < count; ++i) {
    id entity = msg_ul1(entities, "objectAtIndex:", i);
    if (!ns_is_kind(entity, "NSDictionary")) return NO;
    id device = dict_get(entity, "dev-entry");
    id hint = dict_get(entity, "content-hint");
    id mount = dict_get(entity, "mount-point");
    if (!stringField(device) || !isDiskDevice(device) || !stringField(hint) ||
        !stringField(mount) || !isVolumePath(mount)) return NO;
    char line[1536];
    int n = snprintf(line, sizeof line, "%s\t%s\t%s\n", nsutf8(device), nsutf8(hint), nsutf8(mount));
    if (n <= 0 || (usize)n >= sizeof line) return NO;
    msg1(out, "appendString:", nsstr(line));
  }
  return YES;
}

static BOOL renderResult(id object, Operation op, id out) {
  if (!ns_is_kind(object, "NSDictionary")) return NO;
  if (op == Attach) return renderEntities(object, out);
  if (op == Detach) {
    id device = dict_get(object, "dev-entry");
    if (!stringField(device) || !isDiskDevice(device)) return NO;
    id leaf = msg0(device, "lastPathComponent");
    char line[256];
    int n = snprintf(line, sizeof line, "\"%s\" ejected.\n", nsutf8(leaf));
    if (n <= 0 || (usize)n >= sizeof line) return NO;
    msg1(out, "appendString:", nsstr(line));
    return YES;
  }
  id images = dict_get(object, "images");
  if (!ns_is_kind(images, "NSArray")) return NO;
  usize count = msg_ul(images, "count");
  for (usize i = 0; i < count; ++i) {
    id image = msg_ul1(images, "objectAtIndex:", i);
    if (!ns_is_kind(image, "NSDictionary")) return NO;
    id path = dict_get(image, "image-path");
    if (!stringField(path) || !msg_b0(path, "isAbsolutePath")) return NO;
    char header[1536];
    int n = snprintf(header, sizeof header,
                     "================================================\nimage-path      : %s\n",
                     nsutf8(path));
    if (n <= 0 || (usize)n >= sizeof header) return NO;
    msg1(out, "appendString:", nsstr(header));
    if (!renderEntities(image, out)) return NO;
  }
  return YES;
}

static int respond(id reply, Operation op, BOOL plist, BOOL quiet) {
  if (ns_has_prefix(reply, "ERR\n")) {
    id rest = msg_ul1(reply, "substringFromIndex:", 4);
    id parts = msg1(rest, "componentsSeparatedByString:", nsstr("\n"));
    id line = (parts && msg_ul(parts, "count") > 0) ? msg_ul1(parts, "objectAtIndex:", 0) : 0;
    return fail(validField(line) ? line : nsstr("The disk image service declined the request."));
  }
  id bad = nsstr("The disk image service returned an invalid result.");
  if (!ns_has_prefix(reply, "OK\n")) return fail(bad);
  id body = msg_ul1(reply, "substringFromIndex:", 3);
  id raw = msg_ul1(body, "dataUsingEncoding:", kNSUTF8StringEncoding);
  usize format = 0;
  id object = ((id (*)(id, SEL, id, usize, usize*, id*))objc_msgSend)(
      (id)objc_getClass("NSPropertyListSerialization"),
      sel_registerName("propertyListWithData:options:format:error:"),
      raw, 0, &format, 0);
  id text = msg0((id)objc_getClass("NSMutableString"), "string");
  // NSPropertyListXMLFormat_v1_0 == 100
  if (format != 100 || !renderResult(object, op, text)) return fail(bad);
  if (quiet && !plist) return 0;
  id output = plist ? raw : msg_ul1(text, "dataUsingEncoding:", kNSUTF8StringEncoding);
  usize len = output ? msg_ul(output, "length") : 0;
  const void* bytes = output ? (const void*)msg0(output, "bytes") : 0;
  if (!bytes || fwrite(bytes, 1, len, __stdoutp) != len || fflush(__stdoutp))
    return fail(nsstr("Could not write the result."));
  return 0;
}

static int command(int argc, const char** argv) {
  if (argc < 2) return usage();
  id verb = nsstr(argv[1]);
  Operation op;
  if (ns_eq(verb, "attach") || ns_eq(verb, "mount")) op = Attach;
  else if (ns_eq(verb, "detach") || ns_eq(verb, "unmount") || ns_eq(verb, "eject")) op = Detach;
  else if (ns_eq(verb, "info")) op = Info;
  else return usage();

  BOOL plist = NO, quiet = NO, nobrowse = NO, force = NO, options = YES;
  id path = 0, mount = 0;
  for (int i = 2; i < argc; ++i) {
    id arg = nsstr(argv[i]);
    if (!validField(arg)) return fail(nsstr("Use a nonempty UTF-8 argument without control characters."));
    if (!options || !ns_has_prefix(arg, "-")) {
      if (op == Info || path) return usage();
      path = arg;
    } else if (ns_eq(arg, "--")) {
      options = NO;
    } else if (ns_eq(arg, "-plist")) {
      plist = YES;
    } else if (ns_eq(arg, "-quiet")) {
      quiet = YES;
    } else if (op == Detach && ns_eq(arg, "-force")) {
      force = YES;
    } else if (op == Attach && ns_eq(arg, "-nobrowse")) {
      nobrowse = YES;
    } else if (op == Attach && ns_eq(arg, "-mountpoint")) {
      if (mount || ++i >= argc) return usage();
      mount = nsstr(argv[i]);
      if (!isVolumePath(mount)) return fail(nsstr("The mount point must be a single name under /Volumes."));
    } else if (op == Attach && (ns_eq(arg, "-readonly") || ns_eq(arg, "-noverify") || ns_eq(arg, "-noautoopen"))) {
      // Read-only mount only; CLI never opens a viewer.
    } else {
      char msg[512];
      snprintf(msg, sizeof msg,
               "Unsupported option %s for %s. Apfelkern supports read-only DMG volumes.",
               argv[i], argv[1]);
      return fail(nsstr(msg));
    }
  }
  if (op != Info && !path) return usage();
  char payload_buf[4096];
  id payload = 0;
  if (op == Attach) {
    if (!msg_b0(path, "isAbsolutePath")) {
      void* volatile fm_ref = &OBJC_CLASS_$_NSFileManager;
      (void)fm_ref;
      id fm = msg0((id)objc_getClass("NSFileManager"), "defaultManager");
      id cwd = msg0(fm, "currentDirectoryPath");
      path = msg1(cwd, "stringByAppendingPathComponent:", path);
    }
    path = imageSource(path);
    id ext = msg0(msg0(path, "pathExtension"), "lowercaseString");
    struct darwin_stat64 st;
    if (!msg_b0(path, "isAbsolutePath") || !validField(path) || !ns_eq(ext, "dmg") ||
        lstat64_darwin(nsfsrep(path), &st) || (st.mode & kS_IFMT) != kS_IFREG)
      return fail(nsstr("Specify an existing regular .dmg file."));
    int n = snprintf(payload_buf, sizeof payload_buf, "APF-ATTACH\n%s\n%s\n%d",
                     nsutf8(path), mount ? nsutf8(mount) : "", nobrowse ? 1 : 0);
    if (n <= 0 || (usize)n >= sizeof payload_buf) return fail(nsstr("The disk image path is too long."));
    payload = nsstr(payload_buf);
  } else if (op == Detach) {
    if (ns_has_prefix(path, "/Volumes/") && ns_has_suffix(path, "/"))
      path = msg_ul1(path, "substringToIndex:", msg_ul(path, "length") - 1);
    if (!isVolumePath(path) && !isDiskDevice(path))
      return fail(nsstr("Specify a mounted image by /Volumes/name or /dev/diskN."));
    int n = snprintf(payload_buf, sizeof payload_buf, "APF-DETACH\n%s\n%d",
                     nsutf8(path), force ? 1 : 0);
    if (n <= 0 || (usize)n >= sizeof payload_buf) return fail(nsstr("The volume path is too long."));
    payload = nsstr(payload_buf);
  } else {
    payload = nsstr("APF-INFO");
  }
  return respond(request(payload, op == Attach ? 180 : op == Detach ? 30 : 10), op, plist, quiet);
}

int main(int argc, const char** argv) {
  void* pool = objc_autoreleasePoolPush();
  int rc = command(argc, argv);
  objc_autoreleasePoolPop(pool);
  return rc;
}
