#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Linux host only. No SDK, NDK, network listener, firmware or real displays.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d "${TMPDIR:-/tmp}/tux-dual.XXXXXX")
trap 'rm -rf "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/display_layout.c -o "$out/layout"
"$out/layout"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror tests/display_repair.cpp -o "$out/repair"
"$out/repair"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror tests/login_display.cpp -o "$out/login"
(
  cd "$out"
  printf A >original
  printf B >loginwindow-dual
  chmod 755 loginwindow-dual
  ./login
)
"${CXX:-c++}" -std=c++20 -Ikernel -Ikernel/arch/x86_64 tests/session_video.cpp -o "$out/video"
"$out/video"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror tests/window_backdrop.cpp -o "$out/backdrop"
"$out/backdrop"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror tests/registry_search.cpp -o "$out/registry"
"$out/registry"
for test in dual_registry panel_pair; do
  "${CXX:-c++}" -std=c++20 -O0 -pthread -Ikernel -Ikernel/arch/x86_64 \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -fno-exceptions -fno-rtti \
    "tests/$test.cpp" -o "$out/$test"
  "$out/$test"
  "$out/$test" dual
done
"$out/dual_registry" dual high
"$out/dual_registry" dual early
"$out/dual_registry" dual prepare
