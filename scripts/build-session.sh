#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds guest/session (the program that opens the user's graphical session) for x86_64
# macOS, to build/guest-session/tuxintosh-session. Needs clang, ld64.lld and python3. No SDK.
set -e
cd "$(dirname "$0")/.."
OUT=build/guest-session
case "$#:${1:-}" in
  0:) ;;
  1:--dual) OUT=build/guest-session-dual; set -- -DTUX_DUAL_LOGIN=1 ;;
  *) echo "usage: scripts/build-session.sh [--dual]" >&2; exit 2 ;;
esac
mkdir -p "$OUT"
CLANG=${CLANG:-clang}
LD=${LD64:-ld64.lld}
if [ -z "${LD64:-}" ] && [ -n "${ANDROID_NDK:-}" ] && ! command -v "$LD" >/dev/null; then
  LD="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld"
fi
command -v "$LD" > /dev/null || { echo "build-session.sh: no $LD (install lld)" >&2; exit 1; }
for part in session clipboard network network_menu dns_proxy; do
  "$CLANG" "$@" --target=x86_64-apple-macos11.0 -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdinc -fblocks \
    -fno-stack-protector -c "guest/session/$part.c" -o "$OUT/$part.o"
done
"$LD" -arch x86_64 -platform_version macos 11.0 11.0 -adhoc_codesign \
  -sectcreate __TEXT __info_plist guest/session/Info.plist \
  -o "$OUT/tuxintosh-session" "$OUT/session.o" "$OUT/clipboard.o" "$OUT/network.o" "$OUT/network_menu.o" "$OUT/dns_proxy.o" guest/session/libSystem.tbd guest/session/SkyLight.tbd \
  guest/session/CoreFoundation.tbd
# The window server asks for an entitlement, which the linker cannot write.
scripts/sign-entitlements.py "$OUT/tuxintosh-session" guest/session/entitlements.plist
echo "build-session.sh: $OUT/tuxintosh-session"
