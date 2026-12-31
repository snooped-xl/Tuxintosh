#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Linux only. No device access, Mac root, SDK or downloaded media.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d "${TMPDIR:-/tmp}/tux-video.XXXXXX")
trap 'rm -rf "$out"' EXIT
reims=graphics/reims-vgpu
set -- -std=c++20 -Wall -Wextra -Werror -O1 -fno-exceptions -fno-rtti
mkdir "$out/headers"
cp kernel/h264_caps.h kernel/h264_registry.h "$out/headers/"
"${CXX:-c++}" "$@" -I"$out/headers" tests/h264_caps.cpp -o "$out/absent"
"$out/absent"
"${CXX:-c++}" "$@" -Ikernel -I"$reims/guest/kext/src" \
  -I"$reims/crates/reims-vgpu-graphics/include" tests/h264_caps.cpp -o "$out/caps"
"$out/caps"
"${CXX:-c++}" "$@" -Ikernel tests/h264_install.cpp -o "$out/install"
(cd "$out" && ./install)
