// SPDX-License-Identifier: GPL-3.0-or-later
#include "../kernel/exec_alias.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static bool resolver(const char* target, char* out, size_t capacity) {
  if (std::strncmp(target, "/Applications/", 14) != 0) return false;
  const int n = std::snprintf(out, capacity, "%s", target);
  return n > 0 && static_cast<size_t>(n) < capacity;
}

int main() {
  const char manifest[] =
      "/System/Applications/One.app/Contents/MacOS/One\t"
      "/Applications/Replacement One.app/Contents/MacOS/One\r\n"
      "malformed line without a tab\n"
      "/System/Applications/Two.app/Contents/MacOS/Two\t/tmp/Rejected\n";
  char out[128];
  const size_t length = sizeof manifest - 1;
  assert(tuxintosh::exec_alias::match(
      manifest, length, "/System/Applications/One.app/Contents/MacOS/One", out, sizeof out,
      resolver));
  assert(std::strcmp(out, "/Applications/Replacement One.app/Contents/MacOS/One") == 0);
  assert(!tuxintosh::exec_alias::match(
      manifest, length, "/System/Applications/Two.app/Contents/MacOS/Two", out, sizeof out,
      resolver));
  assert(!tuxintosh::exec_alias::match(
      manifest, length, "/System/Applications/Unknown.app/Contents/MacOS/Unknown", out,
      sizeof out, resolver));
  assert(!tuxintosh::exec_alias::match(
      manifest, length, "/System/Applications/One.app/Contents/MacOS/One", out, 4, resolver));
  return 0;
}
