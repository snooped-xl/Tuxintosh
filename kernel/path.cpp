// SPDX-License-Identifier: GPL-3.0-or-later

#include "path.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/vfs.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <cstdlib>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin.h"
#include "log.h"

namespace idroid::path {
namespace {

char g_root[kMax];
char g_shm[kMax + 32];
size_t g_root_len;
char g_cwd[kMax] = "/";
// A thread's own working directory (__pthread_chdir, __pthread_fchdir), or empty: the
// process's. Relative paths the thread names are taken from it while it has one.
thread_local std::string t_cwd;

// Appends component c (length n) to the guest path buffer p (length *len).
bool append(char* p, size_t* len, const char* c, size_t n) {
  if (*len + 1 + n + 1 > kMax) return false;
  if (*len == 0 || p[*len - 1] != '/') p[(*len)++] = '/';
  memcpy(p + *len, c, n);
  *len += n;
  p[*len] = 0;
  return true;
}

void pop(char* p, size_t* len) {
  while (*len > 1 && p[*len - 1] != '/') --*len;
  if (*len > 1) --*len;
  p[*len] = 0;
}

// Tuxintosh: the shared folder (path.h). Both paths have no slash at their end.
constexpr char kLinuxGuest[] = "/Volumes/Linux";
constexpr size_t kLinuxLen = sizeof kLinuxGuest - 1;
char g_linux_host[kMax];
size_t g_linux_len;
dev_t g_linux_dev;
char g_share_host[kMax], g_share_guest[kMax];
size_t g_share_host_len, g_share_guest_len;

bool under(const char* p, const char* top, size_t top_len) {
  return top_len && strncmp(p, top, top_len) == 0 && (p[top_len] == 0 || p[top_len] == '/');
}

bool to_host(const char* guest, char* host) {
  size_t n = strlen(guest);
  if (g_linux_len && under(guest, kLinuxGuest, kLinuxLen)) {
    if (g_linux_len + n - kLinuxLen + 1 > kMax) return false;
    memcpy(host, g_linux_host, g_linux_len);
    memcpy(host + g_linux_len, guest + kLinuxLen, n - kLinuxLen + 1);
    return true;
  }
  if (under(guest, g_share_guest, g_share_guest_len)) {  // Tuxintosh
    if (g_share_host_len + n - g_share_guest_len + 1 > kMax) return false;
    memcpy(host, g_share_host, g_share_host_len);
    memcpy(host + g_share_host_len, guest + g_share_guest_len, n - g_share_guest_len + 1);
    return true;
  }
  if (g_root_len + n + 1 > kMax) return false;
  memcpy(host, g_root, g_root_len);
  memcpy(host + g_root_len, guest, n + 1);
  return true;
}

constexpr size_t kSysCacheSlots = 1024;
// Tuxintosh: each process follows hundreds of paths in the same sealed
// directories. Retain exact keys, including case and spelling, while storing
// their common leading bytes once in read-only data. No cached result or
// writable route storage is shared across processes.
constexpr std::string_view kPrefixes[] = {
    "", "/System/Library/PrivateFrameworks/", "/System/Library/Frameworks/", "/System/Library/"};
struct Location {
  uint16_t head = 0, tail = 0, extra = 0, spill = 0;  // one-based, 0 = unused
  uint8_t prefix = 0;
};
template <size_t Count>
struct RouteText {
  static_assert(Count <= UINT16_MAX);
  std::atomic<size_t> heads{0}, tails{0}, extras{0}, spills{0};
  char first[Count][64], second[Count][64], last[Count][128], overflow[Count][256];

  // Allocate at most once per owner, in first-use order independently in each
  // array. A fork through an insertion inherits a busy (unusable) slot.
  static void reserve(uint16_t& id, std::atomic<size_t>& next) {
    if (!id) id = static_cast<uint16_t>(1 + next.fetch_add(1, std::memory_order_relaxed));
  }

  bool matches(const Location& loc, const char* key, size_t n) const {
    const auto prefix = kPrefixes[loc.prefix];
    if (!prefix.empty()) {
      if (n < prefix.size() || memcmp(key, prefix.data(), prefix.size())) return false;
      n -= prefix.size();
      key += prefix.size();
    }
    if (n <= 64) return !memcmp(first[loc.head - 1], key, n);
    if (memcmp(first[loc.head - 1], key, 64)) return false;
    if (n <= 128) return !memcmp(second[loc.tail - 1], key + 64, n - 64);
    return !memcmp(second[loc.tail - 1], key + 64, 64) &&
           !memcmp(last[loc.extra - 1], key + 128, n - 128);
  }

  // Store the target including its NUL in the first available contiguous
  // space after the key, falling back to a full block for long targets.
  const char* target(const Location& loc, size_t n, size_t bytes) const {
    n -= kPrefixes[loc.prefix].size();
    if (n + bytes <= 64) return first[loc.head - 1] + n;
    if (bytes <= 64 && n + bytes <= 128) return second[loc.tail - 1] + (n > 64 ? n - 64 : 0);
    if (bytes <= 128 && n + bytes <= 256) return last[loc.extra - 1] + (n > 128 ? n - 128 : 0);
    return overflow[loc.spill - 1];
  }

  void put(Location& loc, const char* key, size_t n, const char* value, size_t bytes) {
    loc.prefix = 0;
    for (uint8_t i = 1; i < sizeof kPrefixes / sizeof *kPrefixes; ++i) {
      const auto prefix = kPrefixes[i];
      if (n >= prefix.size() && !memcmp(key, prefix.data(), prefix.size())) {
        loc.prefix = i;
        key += prefix.size();
        n -= prefix.size();
        break;
      }
    }
    reserve(loc.head, heads);
    memcpy(first[loc.head - 1], key, n < 64 ? n : 64);
    if (n > 64) {
      reserve(loc.tail, tails);
      memcpy(second[loc.tail - 1], key + 64, n < 128 ? n - 64 : 64);
    }
    if (n > 128) {
      reserve(loc.extra, extras);
      memcpy(last[loc.extra - 1], key + 128, n - 128);
    }
    if (!value) return;
    if (n + bytes <= 64) {
      memcpy(first[loc.head - 1] + n, value, bytes);
    } else if (bytes <= 64 && n + bytes <= 128) {
      reserve(loc.tail, tails);
      memcpy(second[loc.tail - 1] + (n > 64 ? n - 64 : 0), value, bytes);
    } else if (bytes <= 128 && n + bytes <= 256) {
      reserve(loc.extra, extras);
      memcpy(last[loc.extra - 1] + (n > 128 ? n - 128 : 0), value, bytes);
    } else {
      reserve(loc.spill, spills);
      memcpy(overflow[loc.spill - 1], value, bytes);
    }
  }
};
RouteText<kSysCacheSlots> g_sys_text;
struct alignas(16) SysCacheSlot {
  std::atomic_flag busy{};
  uint8_t kind{0};  // 0 = empty, 1 = dir, 2 = symlink
  uint8_t klen{0};
  uint8_t tlen{0};
  uint16_t tag{0};  // quick reject only, always verify the complete key
  Location text;
};
static_assert(sizeof(SysCacheSlot) == 16);
SysCacheSlot g_sys_cache[kSysCacheSlots];

uint64_t fnv1a(const char* s, size_t n) {
  uint64_t h = 14695981039346656037ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= 1099511628211ull;
  }
  return h;
}

bool has_prefix(const char* s, size_t len, const char* p, size_t plen) {
  return len >= plen && memcmp(s, p, plen) == 0 && (len == plen || s[plen] == '/');
}

bool is_cacheable_system_prefix(const char* guest, size_t len) {
  if (len < 4 || len >= 256 || guest[0] != '/') return false;
  if (has_prefix(guest, len, "/System", 7)) {
    if (has_prefix(guest, len, "/System/Volumes/Data", 20)) return false;
    if (has_prefix(guest, len, "/System/Library/Caches", 22)) return false;
    return true;
  }
  if (has_prefix(guest, len, "/usr", 4)) {
    if (has_prefix(guest, len, "/usr/local", 10)) return false;
    return true;
  }
  return has_prefix(guest, len, "/bin", 4) || has_prefix(guest, len, "/sbin", 5);
}

bool sys_cache_lookup(const char* key, size_t klen, uint64_t h, uint8_t* kind_out,
                      char* target_out, size_t* tlen_out) {
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return false;
  bool hit = false;
  if (slot.kind && slot.tag == static_cast<uint16_t>(h / kSysCacheSlots) &&
      slot.klen == klen && g_sys_text.matches(slot.text, key, klen)) {
    if (slot.kind == 1) {
      *kind_out = 1;
      hit = true;
    } else if (slot.kind == 2) {
      *kind_out = 2;
      if (tlen_out) *tlen_out = slot.tlen;
      // Tuxintosh: the slot lock covers both storage locations.
      memcpy(target_out, g_sys_text.target(slot.text, klen, slot.tlen + 1), slot.tlen + 1);
      hit = true;
    }
  }
  slot.busy.clear(std::memory_order_release);
  return hit;
}

void sys_cache_insert(const char* key, size_t klen, uint64_t h, uint8_t kind,
                      const char* target, size_t tlen) {
  if (klen >= 256 || (kind == 2 && tlen >= 256)) return;
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return;
  slot.tag = static_cast<uint16_t>(h / kSysCacheSlots);
  slot.klen = static_cast<uint8_t>(klen);
  slot.kind = kind;
  slot.tlen = kind == 2 ? static_cast<uint8_t>(tlen) : 0;
  g_sys_text.put(slot.text, key, klen, kind == 2 ? target : nullptr, slot.tlen + 1);
  slot.busy.clear(std::memory_order_release);
}

// Tuxintosh: dyld and bundle lookups repeatedly follow the same sealed
// directories, often through Framework.framework/Resources and Versions/Current.
// Cache only the resolution of the parent. Walk the final component every time
// so stat, open, lstat and readlink see its current metadata and error state.
struct alignas(16) ParentRoute {
  std::atomic_flag busy{};
  uint8_t key_size, path_size, links;
  bool same;
  Location text;
};
constexpr size_t kParentSlots = 128;
ParentRoute g_parents[kParentSlots];
RouteText<kParentSlots> g_parent_text;

struct ParentLookup {
  ParentRoute* slot = nullptr;
  size_t length = 0;
  char key[256];

  bool find(const char* name, size_t len, char* out, size_t& olen, int& links) {
    if (!darwin::g_macos_ssv || len < 12 || len >= 256 || name[0] != '/' ||
        name[len - 1] == '/' || !is_cacheable_system_prefix(name, len)) return false;
    const char* slash = strrchr(name, '/');
    length = static_cast<size_t>(slash - name);
    if (length < 8 || !strcmp(slash + 1, ".") || !strcmp(slash + 1, "..")) return false;
    slot = &g_parents[fnv1a(name, length) % kParentSlots];
    if (slot->busy.test_and_set(std::memory_order_acquire)) { slot = nullptr; return false; }
    bool match = slot->key_size == length && g_parent_text.matches(slot->text, name, length);
    if (match) {
      olen = slot->path_size;
      if (slot->same) {
        memcpy(out, name, olen);
        out[olen] = 0;
      } else {
        memcpy(out, g_parent_text.target(slot->text, length, olen + 1), olen + 1);
      }
      links = slot->links;
    }
    slot->busy.clear(std::memory_order_release);
    if (match) slot = nullptr;
    else memcpy(key, name, length);  // symlink expansion rewrites the pending buffer
    return match;
  }

  void remember(const char* out, size_t olen, int links) {
    ParentRoute* p = slot;
    slot = nullptr;  // resolving a symlink in the leaf must never update its own parent
    if (!p || olen >= sizeof key || p->busy.test_and_set(std::memory_order_acquire)) return;
    // Tuxintosh: the overwhelmingly common unchanged parent needs one copy.
    p->same = olen == length && !memcmp(key, out, olen);
    g_parent_text.put(p->text, key, length, p->same ? nullptr : out, olen + 1);
    p->key_size = static_cast<uint8_t>(length);
    p->path_size = static_cast<uint8_t>(olen);
    p->links = static_cast<uint8_t>(links);
    p->busy.clear(std::memory_order_release);
  }
};

// Tuxintosh: called only while configuring the root before the guest starts.
void reset_routes() {
  for (SysCacheSlot& slot : g_sys_cache) slot.kind = 0;
  for (ParentRoute& slot : g_parents) slot.key_size = 0;
}

}  // namespace

void set_root(const char* r_in) {
  // Absolute: host paths read back from /proc/self/fd are matched against it.
  char abs[kMax];
  const char* r = realpath(r_in, abs) ? abs : r_in;
  g_root_len = strlen(r);
  while (g_root_len > 1 && r[g_root_len - 1] == '/') --g_root_len;
  memcpy(g_root, r, g_root_len);
  g_root[g_root_len] = 0;
  if (!g_shm[0]) snprintf(g_shm, sizeof g_shm, "%s/../.ikernel-shm", g_root);
  reset_routes();  // Tuxintosh
}

const char* root() { return g_root; }
size_t root_len() { return g_root_len; }

// Tuxintosh: the shared folder.
bool set_share(const char* host_dir, const char* guest) {
  char host[kMax], at[kMax], in_root[kMax];
  struct stat st;
  if (!realpath(host_dir, host) || stat(host, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "ikernel: the shared folder %s is not a folder of the host\n", host_dir);
    return false;
  }
  const size_t host_len = strlen(host);
  if (host_len <= 1 || under(host, g_root, g_root_len) || under(g_root, host, host_len)) {
    fprintf(stderr, "ikernel: the shared folder %s must not hold the root and must not be in it\n", host);
    return false;
  }
  // The place in the guest, with the links of its path resolved: resolve compares with it.
  if (guest[0] != '/' || resolve(guest, false, in_root, at) != 0 || strlen(at) <= 1) {
    fprintf(stderr, "ikernel: %s is not a place for the shared folder\n", guest);
    return false;
  }
  // A folder of the root at the same place, so that the folder above lists the name.
  if (mkdir(in_root, 0755) != 0 && errno != EEXIST) {
    fprintf(stderr, "ikernel: cannot make %s for the shared folder: %s\n", in_root, strerror(errno));
    return false;
  }
  if (lstat(in_root, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "ikernel: %s is in the way of the shared folder\n", in_root);
    return false;
  }
  g_share_host_len = host_len;
  memcpy(g_share_host, host, host_len + 1);
  g_share_guest_len = strlen(at);
  memcpy(g_share_guest, at, g_share_guest_len + 1);
  // Tuxintosh: a shared mount may hide a previously resolved sealed path.
  reset_routes();  // Tuxintosh
  return true;
}

bool set_linux_volume(const char* dir) {
  char vol[kMax], host[kMax], at[kMax];
  struct stat st{}, here{};
  struct statfs fs{};
  if (!realpath(dir, host) || !*host || !strcmp(host, "/") || stat(host, &st) ||
      !S_ISDIR(st.st_mode) || statfs(host, &fs) || fs.f_type != 0x65735546 ||
      under(host, g_root, g_root_len) || under(g_root, host, strlen(host)) ||
      in_share(host) || under(g_share_host, host, strlen(host)) ||
      resolve(kLinuxGuest, false, vol, at) != 0 || strcmp(at, kLinuxGuest) ||
      !under(vol, g_root, g_root_len) || in_share(vol)) return false;
  if ((mkdir(vol, 0755) && errno != EEXIST) || lstat(vol, &here) ||
      !S_ISDIR(here.st_mode) || here.st_dev == st.st_dev) return false;
  DIR* d = opendir(vol);
  if (!d) return false;
  bool empty = true;
  errno = 0;
  while (auto* ent = readdir(d)) {
    if (strcmp(ent->d_name, ".") && strcmp(ent->d_name, "..")) { empty = false; break; }
  }
  if (errno) empty = false;
  closedir(d);
  if (!empty) return false;
  strcpy(g_linux_host, host);
  g_linux_len = strlen(host);
  g_linux_dev = st.st_dev;
  reset_routes();
  return true;
}
bool is_linux_dev(unsigned long long dev) { return g_linux_len && g_linux_dev == dev; }
const char* linux_host() { return g_linux_host; }
bool in_linux(const char* host) { return host && under(host, g_linux_host, g_linux_len); }
bool in_share(const char* host) { return in_linux(host) || (host && under(host, g_share_host, g_share_host_len)); }
bool is_share_top(const char* host) { return in_linux(host) ? host[g_linux_len] == 0 : in_share(host) && host[g_share_host_len] == 0; }
const char* share_host() { return g_share_host; }

bool to_guest(const char* host, char* out) {
  const char* rest;
  size_t top = 0;
  if (in_linux(host)) {
    rest = host + g_linux_len;
    top = kLinuxLen;
    memcpy(out, kLinuxGuest, top);
  } else if (in_share(host)) {
    rest = host + g_share_host_len;
    top = g_share_guest_len;
    memcpy(out, g_share_guest, top);
  } else if (under(host, g_root, g_root_len)) {
    rest = host + g_root_len;
  } else {
    return false;
  }
  const size_t n = strlen(rest);
  if (top + n + 2 > kMax) return false;
  memcpy(out + top, rest, n + 1);
  if (top + n == 0) strcpy(out, "/");
  return true;
}

void set_shm_parent(const char* dir) {
  char abs[kMax];
  snprintf(g_shm, sizeof g_shm, "%s/.ikernel-shm", realpath(dir, abs) ? abs : dir);
}

const char* shm_dir() { return g_shm; }
const char* cwd() { return t_cwd.empty() ? g_cwd : t_cwd.c_str(); }

int chdir(const char* guest, bool thread) {
  char host[kMax], resolved[kMax];
  if (int e = resolve(guest, true, host, resolved)) return e;
  struct stat st;
  if (stat(host, &st) != 0) return darwin::err(errno);
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  if (thread) t_cwd = resolved;
  else strcpy(g_cwd, resolved);
  return 0;
}

void thread_cwd_clear() { t_cwd.clear(); }

void fork_child() {
  // XNU's fdcopy: a child forked by a thread with a directory of its own starts there.
  if (t_cwd.empty()) return;
  strcpy(g_cwd, t_cwd.c_str());
  t_cwd.clear();
}

int folded_tree(const char* guest) {
  if (!darwin::g_macos_ssv || !guest || guest[0] != '/' ||
      (guest[1] != 'U' && guest[1] != 'p')) return -1;
  if (g_share_guest_len && under(guest, g_share_guest, g_share_guest_len)) return -1;
  for (int i = 0; i < kFoldedCount; ++i) {
    const char* tree = kFoldedTrees[i];
    if (guest[1] == tree[1] && under(guest, tree, strlen(tree))) return i;
  }
  return -1;
}

// The mount point itself belongs to its original, case-sensitive parent.
static bool folded_leaf(const char* guest) {
  const int index = folded_tree(guest);
  return index >= 0 && guest[strlen(kFoldedTrees[index])] == '/';
}

// Exact spelling wins. For an ordinary miss, look for a unique equivalent in
// the already-walked parent. Keep the on-disk spelling for F_GETPATH and
// relative resolution, and route symlinks back through the normal guest walk.
// A directory imported with two conflicting names must never be resolved by
// readdir order. Never cache a miss in a tree the updater can change.
static int folded_lookup(char* host, char* guest, size_t len, bool& found) {
  found = false;
  if (!len || len > 255) return 0;
  char* leaf = host + strlen(host) - len;
  leaf[-1] = 0;
  int fd = open(host, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
  leaf[-1] = '/';
  if (fd == -1) return errno == ENOENT || errno == ENOTDIR ? 0 : darwin::err(errno);
  DIR* dir = fdopendir(fd);
  if (!dir) { int e = errno; close(fd); return darwin::err(e); }
  char match[256];
  int error = 0;
  for (;;) {
    errno = 0;
    dirent* de = readdir(dir);
    if (!de) { if (errno) error = darwin::err(errno); break; }
    if (strcasecmp(de->d_name, leaf)) continue;
    if (found) { error = darwin::EEXIST_; break; }
    memcpy(match, de->d_name, len + 1);
    found = true;
  }
  closedir(dir);
  if (!error && found) {
    memcpy(leaf, match, len + 1);
    memcpy(guest + strlen(guest) - len, match, len + 1);
  }
  return error;
}

static int resolve_impl(const char* guest, bool follow_last, char* host_out, char* guest_out,
                        const char* base, bool no_link_anywhere,
                        struct stat* st_out, bool* have_st) {
  if (have_st) *have_st = false;
  // pending: the rest of the path still to walk; out: the resolved guest prefix.
  char pending[kMax], out[kMax], link[kMax], tmp[kMax];
  // Tuxintosh: a null path is EFAULT, as XNU answers it. Xcode calls statfs64 with one.
  if (!guest) return darwin::EFAULT_;
  size_t plen = strnlen(guest, kMax);
  if (plen >= kMax) return darwin::ENAMETOOLONG_;
  if (plen == 0) return darwin::ENOENT_;
  memcpy(pending, guest, plen);
  pending[plen] = 0;  // Tuxintosh: terminate our own snapshot even if the caller is changing the name.
  // "/.nofollow/" (XNU vfs_lookup.c lookup_check_for_resolve_prefix) strips the prefix
  // and sets CN_NOFOLLOW_ANY: any symlink encountered during traversal fails with ELOOP
  // (including the final component when follow_last is true), while calls that do not
  // follow the final component (lstat, unlink, rename, open(O_SYMLINK), ...) still
  // address a final symlink itself. Bare "/.nofollow/" resolves to "/".
  static constexpr char kNoFollow[] = "/.nofollow/";
  bool prefixed = false;
  if (plen >= sizeof kNoFollow - 1 && !memcmp(pending, kNoFollow, sizeof kNoFollow - 1)) {
    memmove(pending + 1, pending + sizeof kNoFollow - 1, plen - (sizeof kNoFollow - 1) + 1);
    pending[0] = '/';
    prefixed = true;
  }
  size_t olen;
  if (pending[0] == '/') {  // Tuxintosh: use the same snapshot as the route key.
    out[0] = '/'; out[1] = 0; olen = 1;
  } else {
    const char* b = base ? base : cwd();
    olen = strlen(b);
    memcpy(out, b, olen + 1);
  }
  int links = 0;
  size_t pos = 0;
  // Tuxintosh: only a walk which proved every directory and link immutable
  // can be reused. Restricted walks always inspect each component themselves.
  ParentLookup parent;
  if (!prefixed && !no_link_anywhere && parent.find(pending, plen, out, olen, links))
    pos = parent.length;
  while (true) {
    while (pending[pos] == '/') ++pos;
    if (!pending[pos]) break;
    size_t end = pos;
    while (pending[end] && pending[end] != '/') ++end;
    size_t n = end - pos;
    bool last = true;
    for (size_t k = end; pending[k]; ++k)
      if (pending[k] != '/') { last = false; break; }
    if (last && parent.slot) parent.remember(out, olen, links);  // Tuxintosh
    // "." and ".." are entries of a directory: what they follow has to be one. A file
    // before them is ENOTDIR, as XNU's namei answers, and one that is not there ENOENT.
    if ((n == 1 && pending[pos] == '.') || (n == 2 && pending[pos] == '.' && pending[pos + 1] == '.')) {
      parent.slot = nullptr;  // Tuxintosh: preserve directory checks around . and ..
      if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
      struct stat st;
      if (lstat(tmp, &st) != 0) return darwin::err(errno);
      if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
      if (n == 2) pop(out, &olen);
      pos = end;
      continue;
    }
    size_t saved = olen;
    if (!append(out, &olen, pending + pos, n)) return darwin::ENAMETOOLONG_;
    pos = end;
    // An operation on the leaf itself (rename, unlink, O_EXCL, lstat)
    // must resolve its spelling but must not follow a final symbolic link.
    const bool leaf_only = last && !follow_last;
    if (leaf_only && !folded_leaf(out)) break;
    // A lookup that may pass through no link is left to the walk below, which answers it.
    const bool cacheable = !prefixed && !no_link_anywhere && is_cacheable_system_prefix(out, olen) &&
                           darwin::is_macos_sealed_guest_path(out) &&
                           !under(out, g_share_guest, g_share_guest_len);
    if (!cacheable) parent.slot = nullptr;  // Tuxintosh: no mutable ancestor
    uint64_t ch = 0;
    ssize_t ln = 0;
    if (cacheable) {
      ch = fnv1a(out, olen);
      uint8_t ckind = 0;
      size_t clen = 0;
      if (sys_cache_lookup(out, olen, ch, &ckind, link, &clen)) {
        if (ckind == 1 && !last) continue;
        if (ckind == 2) {
          ln = static_cast<ssize_t>(clen);
          goto follow_link;
        }
      }
    }
    if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
    struct stat st;
    if (lstat(tmp, &st) != 0) {
      parent.slot = nullptr;
      if (errno != ENOENT || !folded_leaf(out)) continue;
      bool found;
      if (int e = folded_lookup(tmp, out, n, found)) return e;
      if (!found || lstat(tmp, &st) != 0) continue;
    }
    if (leaf_only) break;
    if (!S_ISLNK(st.st_mode)) {
      if (!S_ISDIR(st.st_mode)) parent.slot = nullptr;  // Tuxintosh
      if (cacheable && !last && S_ISDIR(st.st_mode)) sys_cache_insert(out, olen, ch, 1, nullptr, 0);
      if (last && follow_last && st_out && have_st) {
        *st_out = st;
        *have_st = true;
      }
      continue;
    }
    // A lookup that may not pass through a link at all stops at the first one it meets in
    // the middle of the path, the way XNU's namei answers FSOPT_NOFOLLOW_ANY. A path
    // under "/.nofollow/" (that prefix taken off above) passes through none: that is
    // XNU's own rule (vfs_lookup.c), and the one main's resolver keeps as well.
    if (prefixed || no_link_anywhere || ++links > 32) return darwin::ELOOP_;
    ln = readlink(tmp, link, sizeof link - 1);
    if (ln <= 0) { parent.slot = nullptr; continue; }  // Tuxintosh
    link[ln] = 0;
    if (cacheable) sys_cache_insert(out, olen, ch, 2, link, static_cast<size_t>(ln));
    goto do_rewrite;
  follow_link:
    if (prefixed || no_link_anywhere || ++links > 32) return darwin::ELOOP_;
  do_rewrite:
    // New pending = link target + rest of the old pending.
    size_t rest = strlen(pending + pos);
    if (static_cast<size_t>(ln) + rest + 1 >= kMax) return darwin::ENAMETOOLONG_;
    // Tuxintosh: preserve the intermediate expansion limit for every possible leaf.
    if (static_cast<size_t>(ln) >= sizeof parent.key ||
        static_cast<size_t>(ln) + rest + 1 >= kMax - sizeof parent.key) parent.slot = nullptr;
    memmove(pending + ln, pending + pos, rest + 1);
    memcpy(pending, link, ln);
    pos = 0;
    if (link[0] == '/') { out[0] = '/'; out[1] = 0; olen = 1; }
    else { olen = saved; out[olen] = 0; if (olen == 0) { out[0] = '/'; out[1] = 0; olen = 1; } }
  }
  if (guest_out) memcpy(guest_out, out, olen + 1);
  // Device nodes are the host's (null, zero, random, urandom, tty, ...).
  if (strncmp(out, "/dev/", 5) == 0 && olen < kMax) {
    if (have_st) *have_st = false;
    memcpy(host_out, out, olen + 1);
    return 0;
  }
  if (!to_host(out, host_out)) return darwin::ENAMETOOLONG_;
  ILOG(kPath, "path %s -> %s", guest, host_out);
  return 0;
}

int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out,
            const char* base, bool no_link_anywhere) {
  return resolve_impl(guest, follow_last, host_out, guest_out, base, no_link_anywhere,
                      nullptr, nullptr);
}

int resolve_stat(const char* guest, bool follow_last, char* host_out, struct stat* st_out,
                 bool* have_st, const char* base) {
  return resolve_impl(guest, follow_last, host_out, nullptr, base, false, st_out, have_st);
}

namespace {

const char* webkit_cache_dir(const char* guest) {
  if (const char* c = strstr(guest, "/NetworkCache/")) return c;
  return strstr(guest, "/WebKitCache/");
}

bool network_cache_link(const char* src, const char* dst) {
  const char* cache = webkit_cache_dir(src + g_root_len);
  const char* blobs = cache ? strstr(cache, "/Blobs/") : nullptr;
  if (!blobs || strncmp(src, dst, blobs - src)) return false;
  std::string_view record(dst + (blobs - src));
  return record.starts_with("/Records/") && record.ends_with("-blob");
}

// WebKit counts each immutable body once via Blobs and deletes it when only
// that name remains. Android can deny hard links, so give the hash and records
// aliases to one file outside WebKit's non-recursive scan of Blobs.
int publish_blob(int fd, const char* src, const char* dst) {
  std::string body = src;
  uint32_t links = 1;
  if (body.find("/Blobs/.idroid/") != std::string::npos) {
    if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links) return EIO;
  } else {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return EACCES;
    std::string parent = body.substr(0, body.rfind('/') + 1);
    std::string dir = parent + ".idroid";
    std::string target = ".idroid/" + std::to_string(st.st_ino);
    body = parent + target;
    if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return errno;
    if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode)) return ENOTDIR;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return errno;
    // Exchange the file and its alias without a window where the hash is missing.
    if (symlink(target.c_str(), body.c_str())) return errno;
    if (syscall(SYS_renameat2, AT_FDCWD, src, AT_FDCWD, body.c_str(), 2 /*RENAME_EXCHANGE*/)) {
      int error = errno;
      unlink(body.c_str());
      return error;
    }
  }
  if (symlink(body.c_str() + g_root_len, dst)) return errno;
  ++links;
  if (!fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return 0;
  int error = errno;
  unlink(dst);
  return error;
}

}  // namespace

int link_fallback(const char* src, const char* dst, int error) {
  if (error != EACCES && error != EPERM) return error;
  if (strncmp(src, g_root, g_root_len) || src[g_root_len] != '/' || !network_cache_link(src, dst))
    return error;
  struct stat st;
  if (!lstat(dst, &st)) return EEXIST;
  int fd = open(src, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return errno;
  error = flock(fd, LOCK_EX) ? errno : publish_blob(fd, src, dst);
  close(fd);
  return error;
}

int unlink_file(const char* name) {
  if (strncmp(name, g_root, g_root_len) || name[g_root_len] != '/' ||
      !webkit_cache_dir(name + g_root_len) ||
      (!strstr(name + g_root_len, "/Blobs/") && !std::string_view(name).ends_with("-blob")))
    return unlink(name);
  char body[kMax];
  if (resolve(name + g_root_len, true, body) || !strcmp(body, name)) return unlink(name);
  const char* backing = strstr(body, "/Blobs/.idroid/");
  if (!backing || strncmp(body, name, backing - body)) return unlink(name);
  int fd = open(body, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return errno == ENOENT ? unlink(name) : -1;
  uint32_t links;
  int error = 0;
  if (flock(fd, LOCK_EX)) error = errno;
  else if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links || !links) {
    error = unlink(name) ? errno : 0;
  } else {
    --links;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) error = errno;
    else if (unlink(name)) {
      error = errno;
      ++links;
      fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0);
    } else if (!links && unlink(body)) error = errno;
  }
  close(fd);
  if (!error) return 0;
  errno = error;
  return -1;
}

}  // namespace idroid::path
