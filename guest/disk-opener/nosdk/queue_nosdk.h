// SPDX-License-Identifier: GPL-3.0-or-later
// Freestanding (no MacOSX.sdk) shared queue transport for apfelkern-disk and
// ApfelkernDiskImageOpener. Mirrors guest/disk-opener/DiskImageQueue.h.
#pragma once

typedef void* id;
typedef void* SEL;
typedef void* Class;
typedef signed char BOOL;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long usize;
typedef long isize;
typedef long long i64;
typedef unsigned long long u64;

enum { NO = 0, YES = 1 };
enum { kNSNotFound = 0x7fffffffffffffffLL };
enum { kNSUTF8StringEncoding = 4 };

// Darwin open(2) flags (kernel/darwin.h).
enum {
  kO_RDONLY = 0,
  kO_WRONLY = 1,
  kO_NONBLOCK = 0x4,
  kO_NOFOLLOW = 0x100,
  kO_CREAT = 0x200,
  kO_EXCL = 0x800,
  kO_DIRECTORY = 0x100000,
  kO_CLOEXEC = 0x1000000,
};

// Darwin errno values.
enum { kENOENT = 2, kEINTR = 4, kELOOP = 62 };

// Darwin mode / mount bits.
enum {
  kS_IFMT = 0170000,
  kS_IFDIR = 0040000,
  kS_IFREG = 0100000,
  kMNT_RDONLY = 0x1,
};

// Darwin x86_64 struct stat64 (144 bytes, kernel/darwin.h).
struct darwin_timespec {
  i64 sec;
  i64 nsec;
};
struct darwin_stat64 {
  int dev;
  u16 mode;
  u16 nlink;
  u64 ino;
  u32 uid;
  u32 gid;
  int rdev;
  int pad0;
  struct darwin_timespec atime, mtime, ctime, birthtime;
  i64 size;
  i64 blocks;
  int blksize;
  u32 flags;
  u32 gen;
  int lspare;
  i64 qspare[2];
};
_Static_assert(sizeof(struct darwin_stat64) == 144, "darwin_stat64 size");

// Darwin x86_64 struct statfs64 (2168 bytes, kernel/bsd_fs.cpp).
struct darwin_statfs64 {
  u32 f_bsize;
  int f_iosize;
  u64 f_blocks;
  u64 f_bfree;
  u64 f_bavail;
  u64 f_files;
  u64 f_ffree;
  int f_fsid[2];
  u32 f_owner;
  u32 f_type;
  u32 f_flags;
  u32 f_fssubtype;
  char f_fstypename[16];
  char f_mntonname[1024];
  char f_mntfromname[1024];
  u32 f_flags_ext;
  u32 f_reserved[7];
};
_Static_assert(sizeof(struct darwin_statfs64) == 2168, "darwin_statfs64 size");

typedef struct {
  usize location;
  usize length;
} NSRange;

// libSystem imports
extern int* __error(void);
extern void* __stdoutp;
extern void* __stderrp;
extern int open(const char*, int, ...);
extern int openat(int, const char*, int, ...);
extern isize read(int, void*, usize);
extern isize write(int, const void*, usize);
extern int close(int);
extern int renameat(int, const char*, int, const char*);
extern int unlinkat(int, const char*, int);
extern int usleep(u32);
extern void arc4random_buf(void*, usize);
extern int lstat64_darwin(const char*, struct darwin_stat64*) __asm__("_lstat$INODE64");
extern int fstat64_darwin(int, struct darwin_stat64*) __asm__("_fstat$INODE64");
extern int statfs64_darwin(const char*, struct darwin_statfs64*) __asm__("_statfs$INODE64");
extern int printf(const char*, ...);
extern int fprintf(void*, const char*, ...);
extern int snprintf(char*, usize, const char*, ...);
extern usize fwrite(const void*, usize, usize, void*);
extern int fflush(void*);
extern int strcmp(const char*, const char*);
extern int strncmp(const char*, const char*, usize);
extern usize strlen(const char*);
extern usize strspn(const char*, const char*);
extern void* memchr(const void*, int, usize);
extern void* memcpy(void*, const void*, usize);
extern void* memset(void*, int, usize);

// libobjc imports
extern Class objc_getClass(const char*);
extern SEL sel_registerName(const char*);
extern void objc_msgSend(void);
extern void* objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void*);
extern id objc_retain(id);
extern void objc_release(id);

// CoreFoundation imports
extern void CFRelease(const void*);
extern double CFAbsoluteTimeGetCurrent(void);

// Foundation imports
extern id NSHomeDirectory(void);

// Convenience objc_msgSend wrappers
static inline id msg0(id o, const char* s) {
  return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(s));
}
static inline id msg1(id o, const char* s, const void* a) {
  return ((id (*)(id, SEL, const void*))objc_msgSend)(o, sel_registerName(s), a);
}
static inline id msg2(id o, const char* s, const void* a, const void* b) {
  return ((id (*)(id, SEL, const void*, const void*))objc_msgSend)(o, sel_registerName(s), a, b);
}
static inline id msg3(id o, const char* s, const void* a, const void* b, const void* c) {
  return ((id (*)(id, SEL, const void*, const void*, const void*))objc_msgSend)(o, sel_registerName(s), a, b, c);
}
static inline usize msg_ul(id o, const char* s) {
  return ((usize (*)(id, SEL))objc_msgSend)(o, sel_registerName(s));
}
static inline id msg_ul1(id o, const char* s, usize a) {
  return ((id (*)(id, SEL, usize))objc_msgSend)(o, sel_registerName(s), a);
}
static inline BOOL msg_b0(id o, const char* s) {
  return ((BOOL (*)(id, SEL))objc_msgSend)(o, sel_registerName(s));
}
static inline BOOL msg_b1(id o, const char* s, const void* a) {
  return ((BOOL (*)(id, SEL, const void*))objc_msgSend)(o, sel_registerName(s), a);
}
static inline double msg_d0(id o, const char* s) {
  return ((double (*)(id, SEL))objc_msgSend)(o, sel_registerName(s));
}
static inline NSRange msg_range1(id o, const char* s, id a) {
  return ((NSRange (*)(id, SEL, id))objc_msgSend)(o, sel_registerName(s), a);
}

static inline id nsstr(const char* cstr) {
  if (!cstr) return 0;
  return ((id (*)(id, SEL, const char*))objc_msgSend)(
      (id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), cstr);
}

static inline const char* nsutf8(id s) {
  if (!s) return 0;
  return ((const char* (*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String"));
}

static inline const char* nsfsrep(id s) {
  if (!s) return 0;
  return ((const char* (*)(id, SEL))objc_msgSend)(s, sel_registerName("fileSystemRepresentation"));
}

static inline id ns_append(id a, const char* suffix) {
  return msg1(a, "stringByAppendingString:", nsstr(suffix));
}

static inline BOOL ns_has_prefix(id s, const char* p) {
  return s ? msg_b1(s, "hasPrefix:", nsstr(p)) : NO;
}

static inline BOOL ns_has_suffix(id s, const char* p) {
  return s ? msg_b1(s, "hasSuffix:", nsstr(p)) : NO;
}

static inline BOOL ns_eq(id a, const char* b) {
  return a ? msg_b1(a, "isEqualToString:", nsstr(b)) : NO;
}

static inline BOOL ns_eq_id(id a, id b) {
  return (a && b) ? msg_b1(a, "isEqualToString:", b) : NO;
}

static inline BOOL ns_is_kind(id obj, const char* cls_name) {
  if (!obj) return NO;
  Class cls = objc_getClass(cls_name);
  return cls ? msg_b1(obj, "isKindOfClass:", cls) : NO;
}

static const char kInboxPath[] = "/Library/Application Support/Apfelkern/DiskImages";

static BOOL validField(id text) {
  if (!text || msg_ul(text, "length") == 0) return NO;
  id cs_cls = (id)objc_getClass("NSCharacterSet");
  id ctrl = msg0(cs_cls, "controlCharacterSet");
  id nl = msg0(cs_cls, "newlineCharacterSet");
  if (msg_range1(text, "rangeOfCharacterFromSet:", ctrl).location != (usize)kNSNotFound) return NO;
  if (msg_range1(text, "rangeOfCharacterFromSet:", nl).location != (usize)kNSNotFound) return NO;
  return YES;
}

static id imageSource(id path) {
  id standard = msg0(path, "stringByStandardizingPath");
  if (ns_has_prefix(standard, "/tmp/") || ns_has_prefix(standard, "/var/folders/"))
    return msg1(nsstr("/private"), "stringByAppendingString:", standard);
  return standard;
}

static BOOL isVolumePath(id name) {
  if (!ns_has_prefix(name, "/Volumes/") || !validField(name)) return NO;
  id leaf = msg_ul1(name, "substringFromIndex:", 9);
  if (!leaf || msg_ul(leaf, "length") == 0) return NO;
  if (msg_b1(leaf, "containsString:", nsstr("/"))) return NO;
  if (ns_eq(leaf, ".") || ns_eq(leaf, "..")) return NO;
  return YES;
}

static BOOL isDiskDevice(id name) {
  if (!ns_has_prefix(name, "/dev/disk") || !validField(name)) return NO;
  const char* p = nsutf8(name);
  if (!p) return NO;
  p += 9;
  usize length = strspn(p, "0123456789");
  if (!length) return NO;
  p += length;
  if (*p == 's') {
    length = strspn(++p, "0123456789");
    if (!length) return NO;
    p += length;
  }
  return *p == 0;
}

static id uniqueID(void) {
  u8 rnd[16];
  arc4random_buf(rnd, sizeof rnd);
  static const char hex[] = "0123456789abcdef";
  char buf[33];
  for (int i = 0; i < 16; ++i) {
    buf[i * 2] = hex[rnd[i] >> 4];
    buf[i * 2 + 1] = hex[rnd[i] & 0xf];
  }
  buf[32] = 0;
  return nsstr(buf);
}

static int queueFD(void) {
  return open(kInboxPath, kO_DIRECTORY | kO_RDONLY | kO_CLOEXEC | kO_NOFOLLOW);
}

static BOOL submit(int dir, id token, id payload) {
  const char* tmp = nsutf8(ns_append(token, ".part"));
  const char* request = nsutf8(ns_append(token, ".request"));
  id data = msg_ul1(payload, "dataUsingEncoding:", kNSUTF8StringEncoding);
  usize len = data ? msg_ul(data, "length") : 0;
  if (!tmp || !request || !len || len > 4096) return NO;
  const char* bytes = (const char*)msg0(data, "bytes");
  int fd = openat(dir, tmp, kO_WRONLY | kO_CREAT | kO_EXCL | kO_NOFOLLOW | kO_CLOEXEC, 0600);
  if (fd < 0) return NO;
  usize pos = 0;
  while (pos < len) {
    isize wrote = write(fd, bytes + pos, len - pos);
    if (wrote < 0 && *__error() == kEINTR) continue;
    if (wrote <= 0) break;
    pos += (usize)wrote;
  }
  BOOL ok = (close(fd) == 0 && pos == len && renameat(dir, tmp, dir, request) == 0);
  if (!ok) unlinkat(dir, tmp, 0);
  return ok;
}

static id readReply(int dir, id token) {
  const char* name = nsutf8(ns_append(token, ".reply"));
  if (!name) return nsstr("ERR\nCannot read the disk image service response.");
  int fd = openat(dir, name, kO_RDONLY | kO_CLOEXEC | kO_NOFOLLOW | kO_NONBLOCK);
  if (fd < 0) {
    if (*__error() == kENOENT) return 0;
    if (*__error() == kELOOP) unlinkat(dir, name, 0);
    return nsstr("ERR\nCannot read the disk image service response.");
  }
  struct darwin_stat64 st;
  id data = 0;
  isize pos = 0;
  if (fstat64_darwin(fd, &st) == 0 && (st.mode & kS_IFMT) == kS_IFREG &&
      st.size > 0 && st.size <= 256 * 1024) {
    data = msg_ul1((id)objc_getClass("NSMutableData"), "dataWithLength:", (usize)st.size);
    char* buf = data ? (char*)msg0(data, "mutableBytes") : 0;
    if (buf) {
      while (pos < st.size) {
        isize n = read(fd, buf + pos, (usize)(st.size - pos));
        if (n < 0 && *__error() == kEINTR) continue;
        if (n <= 0) break;
        pos += n;
      }
      if (pos != st.size || memchr(buf, 0, (usize)pos)) pos = 0;
    }
  }
  close(fd);
  unlinkat(dir, name, 0);
  id text = 0;
  if (pos && data) {
    id alloced = msg0((id)objc_getClass("NSString"), "alloc");
    text = ((id (*)(id, SEL, id, usize))objc_msgSend)(
        alloced, sel_registerName("initWithData:encoding:"), data, kNSUTF8StringEncoding);
    if (text) text = msg0(text, "autorelease");
  }
  return text ? text : nsstr("ERR\nThe disk image service returned an invalid reply.");
}
