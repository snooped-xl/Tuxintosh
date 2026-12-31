#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-build only. The SDK headers and linker stubs are read from the local CLT.
set -eu
cd "$(dirname "$0")"
data=${XDG_DATA_HOME:-"$HOME/.local/share"}
system="$data/Tuxintosh/root"
if [ ! -d "$system" ] && [ -d "$data/Apfelkern/root" ]; then system="$data/Apfelkern/root"; fi
SDKROOT=${SDKROOT:-"$system/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"}
CLANG=${CLANG:-clang}
LD64=${LD64:-ld64.lld}
if ! command -v "$LD64" >/dev/null; then
    for candidate in "$HOME"/Android/Sdk/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld; do
        if [ -x "$candidate" ]; then LD64="$candidate"; break; fi
    done
fi
test -r "$SDKROOT/usr/lib/libSystem.tbd" || { echo "Set SDKROOT to a macOS SDK" >&2; exit 1; }
app="$PWD/Tuxintosh Disk Image Opener.app/Contents"
exe="$app/MacOS/TuxintoshDiskImageOpener"
mkdir -p "$app/MacOS" "$app/Resources" "$PWD/build"
export TMPDIR="$PWD/build" CLANG_MODULE_CACHE_PATH="$PWD/build/ModuleCache"
cp Info.plist "$app/Info.plist"
"$CLANG" -target x86_64-apple-macos12.0 -isysroot "$SDKROOT" -fobjc-arc -fblocks \
    -fno-modules -O2 -Wall -Wextra -Werror -c DiskImageOpener.m -o build/opener.o
"$LD64" -arch x86_64 -platform_version macos 12.0 26.5 -syslibroot "$SDKROOT" \
    -adhoc_codesign -no_fixup_chains -o "$exe" build/opener.o \
    -framework AppKit -framework Foundation -framework CoreServices \
    -framework UniformTypeIdentifiers -framework CoreFoundation -lobjc -lSystem
"$CLANG" -target x86_64-apple-macos12.0 -isysroot "$SDKROOT" -fobjc-arc -fblocks \
    -fno-modules -O2 -Wall -Wextra -Werror -c DiskImageCLI.m -o build/cli.o
"$LD64" -arch x86_64 -platform_version macos 12.0 26.5 -syslibroot "$SDKROOT" \
    -adhoc_codesign -no_fixup_chains -o build/apfelkern-disk build/cli.o \
    -framework Foundation -lobjc -lSystem
python3 verify.py
