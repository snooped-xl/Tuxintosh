// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: the storage class of a protected folder.
//
// macOS protects some folders of the system. Each of them has a storage class, a name that
// says which programs can write to it. The installer of macOS takes the classes from
// /System/Library/Sandbox/rootless.conf and writes the class of a folder into its extended
// attribute com.apple.rootless. A daemon then asks the kernel if a folder has the class
// that it expects, and refuses to work in a folder that does not. For example,
// xpcroleaccountd copies an XPC service that runs as another user into
// /private/var/db/com.apple.xpc.roleaccountd.staging, and only if that folder has the class
// RoleAccountStaging. Without the answer no such service starts (the license step of Xcode
// is one of them).
//
// Here the class is the same attribute of the host file, under the name that every Darwin
// attribute has on the host (user. and the Darwin name). `fwprep intel` writes it for the
// paths of rootless.conf, and the Sandbox call 0x105 of the guest writes it (bsd.cpp).
//
// The question is the sandbox check that rootless_check_trusted_internal of
// libsystem_sandbox makes (macOS 26.7.3): operation file-write-data, flags 0x20000005, a
// path or a file descriptor, and the name of the class. This is new code.
#include "rootless.h"

#include <sys/xattr.h>

#include <cstring>

#include "path.h"

namespace apfelkern {
namespace {
constexpr const char* kClassAttr = "user.com.apple.rootless";
constexpr uint64_t kFilterPath = 1;
constexpr uint64_t kFilterFd = 0xf0;
}  // namespace

bool has_storage_class(uint64_t type, uint64_t target, const char* storage_class) {
  if (!storage_class || !*storage_class) return false;
  char value[128];
  ssize_t n = -1;
  if (type == kFilterPath) {
    char host[idroid::path::kMax];
    if (!target || idroid::path::resolve(reinterpret_cast<const char*>(target), true, host)) return false;
    n = getxattr(host, kClassAttr, value, sizeof value - 1);
  } else if (type == kFilterFd) {
    n = fgetxattr(static_cast<int>(target), kClassAttr, value, sizeof value - 1);
  }
  if (n <= 0) return false;
  value[n] = 0;
  return strcmp(value, storage_class) == 0;
}
}  // namespace apfelkern
