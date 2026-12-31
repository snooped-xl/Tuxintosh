#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build Tuxintosh Disk Image Opener.app and apfelkern-disk without MacOSX.sdk.
set -eu
cd "$(dirname "$0")"
CLANG=${CLANG:-clang}
LD64=${LD64:-ld64.lld}
if ! command -v "$LD64" >/dev/null; then
    for candidate in "${ANDROID_NDK:-}"/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld \
                     "$HOME"/Android/Sdk/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld; do
        if [ -x "$candidate" ]; then LD64="$candidate"; break; fi
    done
fi
command -v "$LD64" >/dev/null || { echo "build-nosdk.sh: no $LD64 (install lld or set ANDROID_NDK)" >&2; exit 1; }

app="$PWD/Tuxintosh Disk Image Opener.app/Contents"
exe="$app/MacOS/TuxintoshDiskImageOpener"
mkdir -p "$app/MacOS" "$app/Resources" "$PWD/build"
cp Info.plist "$app/Info.plist"

"$CLANG" --target=x86_64-apple-macos12.0 -O2 -Wall -Wextra -Werror \
    -ffreestanding -fno-builtin -nostdinc -fblocks -fno-stack-protector \
    -c nosdk/opener_nosdk.c -o build/opener.o
"$LD64" -arch x86_64 -platform_version macos 12.0 12.0 \
    -adhoc_codesign -no_fixup_chains -o "$exe" build/opener.o \
    nosdk/AppKit.tbd nosdk/Foundation.tbd nosdk/CoreServices.tbd \
    nosdk/CoreFoundation.tbd nosdk/UniformTypeIdentifiers.tbd \
    nosdk/libobjc.tbd nosdk/libSystem.tbd

"$CLANG" --target=x86_64-apple-macos12.0 -O2 -Wall -Wextra -Werror \
    -ffreestanding -fno-builtin -nostdinc -fblocks -fno-stack-protector \
    -c nosdk/cli_nosdk.c -o build/cli.o
"$LD64" -arch x86_64 -platform_version macos 12.0 12.0 \
    -adhoc_codesign -no_fixup_chains -o build/apfelkern-disk build/cli.o \
    nosdk/Foundation.tbd nosdk/CoreFoundation.tbd \
    nosdk/libobjc.tbd nosdk/libSystem.tbd

python3 verify.py
