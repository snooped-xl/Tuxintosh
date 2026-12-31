// SPDX-License-Identifier: GPL-3.0-or-later

// Guest paths: the guest's "/" is the rootfs directory on the host. Symbolic links are
// resolved here, component by component, so that absolute link targets stay inside the
// root (the firmware has many: /var -> private/var, /System/Cryptexes/OS -> ...).
#pragma once
#include <cstddef>
#include <cstring>

struct stat;

namespace idroid::path {

inline constexpr size_t kMax = 4096;

// True when a guest path carries Darwin's "/.nofollow/" prefix (XNU CN_NOFOLLOW_ANY).
inline bool has_nofollow_prefix(const char* guest) {
  return guest && strncmp(guest, "/.nofollow/", 11) == 0;
}

void set_root(const char* host_root);
const char* root();
size_t root_len();
// The host directory of this boot's shared memory files (POSIX shared memory and
// semaphores, IOSurfaces, memory entries): .ikernel-shm beside the root, where the guest
// cannot list or clean it. A boot empties it. set_shm_parent puts it in another directory
// (--scratch), so that a program can run beside a system booted on the same root.
void set_shm_parent(const char* host_dir);
const char* shm_dir();
// The calling thread's working directory (a resolved guest path): its own, or else the
// process's.
const char* cwd();
// Changes the process's working directory, or with thread the calling thread's own
// (__pthread_chdir); returns 0 or a Darwin errno.
int chdir(const char* guest, bool thread = false);
// The calling thread goes back to the process's working directory (__pthread_fchdir(-1)).
void thread_cwd_clear();
// In a child just forked: the forking thread's own directory becomes the process's.
void fork_child();

// Resolves a guest path (relative to cwd or dirfd_guest_path if not null) to a host path.
// follow_last: resolve a symbolic link in the last component. Returns 0 or a Darwin
// errno (ELOOP, ENAMETOOLONG). A missing component is not an error here: the host call
// on the result reports it. A path that begins "/.nofollow/" loses that prefix and forbids
// traversing any symbolic link (ELOOP for intermediate links, and for the last component
// when follow_last is true), matching XNU's lookup_check_for_resolve_prefix / CN_NOFOLLOW_ANY.
// no_link_anywhere, when true, applies the same restriction for explicit flags such as
// FSOPT_NOFOLLOW_ANY.
int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out = nullptr,
            const char* base_guest = nullptr, bool no_link_anywhere = false);
// Like resolve(), and also gives the final component's lstat metadata, where the walk took
// one that is not a link, so the caller need not stat the same file again. have_st says
// whether it did.
int resolve_stat(const char* guest, bool follow_last, char* host_out, struct stat* st_out,
                 bool* have_st, const char* base_guest = nullptr);

// Tuxintosh: the shared folder. One folder of the host is a folder of the guest, as a
// mounted volume is: the guest path `guest` and all below it name `host_dir` and what is
// in it. resolve walks the links of the folder as guest paths, so a link in it does not
// lead to another place of the host. Returns false, with the reason in the log, if the
// folders cannot be used. Call it once, after set_root and before the first program.
// A separate filtered Linux mount, never the raw host root.
constexpr int kLinuxFsid = 0x10000e1;
bool set_linux_volume(const char* host);
bool in_linux(const char* host);
bool is_linux_dev(unsigned long long dev);
const char* linux_host();
bool set_share(const char* host_dir, const char* guest);
// The host path is the shared folder or is in it.
bool in_share(const char* host);
// The host path is the shared folder. The guest must not remove or rename this one.
bool is_share_top(const char* host);
const char* share_host();  // "" with no shared folder
// The guest path of a host path of the root or of the shared folder. False for another one.
bool to_guest(const char* host, char* guest_out);

// Private, case-preserving compatibility trees. Each has an independent
// guest volume identity so NSURL can query its capabilities by filesystem ID.
// The parent of each tree retains its native lookup rules. An .app must
// remain a regular bundle on Data: Finder opens a mounted root as a folder.
inline constexpr const char* kFoldedTrees[] = {
    "/Users/darwin/Library/Application Support/Steam",
    "/private/var/root/Library/Application Support/Steam",
};
inline constexpr int kFoldedCount = sizeof kFoldedTrees / sizeof kFoldedTrees[0];
// Return the index of the tree containing a resolved guest path, or -1.
int folded_tree(const char* guest);

// Resolved host paths. After link fails, return the Linux errno or zero for
// a shared WebKit cache body (NetworkCache on iOS, WebKitCache on macOS).
// unlink_file follows unlink(2)'s return convention.
int link_fallback(const char* src, const char* dst, int error);
int unlink_file(const char* name);

}  // namespace idroid::path
