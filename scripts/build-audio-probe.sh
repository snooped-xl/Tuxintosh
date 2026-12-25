#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Build only. This does not install or launch the sound check.
set -eu
cd "$(dirname "$0")/.."
OUT=build/guest-audio-mac
mkdir -p "$OUT"
CLANG=${CLANG:-clang}
LD=${LD64:-ld64.lld}
if ! command -v "$LD" >/dev/null; then
  for bin in "${ANDROID_HOME:-$HOME/Android/Sdk}"/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/bin; do
    if [ -x "$bin/ld64.lld" ]; then
      LD="$bin/ld64.lld"
      if ! command -v "$CLANG" >/dev/null; then CLANG="$bin/clang"; fi
    fi
  done
fi
# Handwritten link-time import lists for the public framework entry points.
imports() {
  cat > "$OUT/$1.tbd" <<TBD
--- !tapi-tbd
tbd-version: 4
targets: [ x86_64-macos ]
install-name: '$2'
exports:
  - targets: [ x86_64-macos ]
    symbols: [ $3 ]
...
TBD
}
FW=/System/Library/Frameworks
imports System /usr/lib/libSystem.B.dylib '_dprintf, _sin, _usleep, _memset, _memcpy, _strcmp, dyld_stub_binder'
imports CF "$FW/CoreFoundation.framework/Versions/A/CoreFoundation" '_CFStringGetCString, _CFRelease, _CFEqual, ___CFConstantStringClassReference'
imports CA "$FW/CoreAudio.framework/Versions/A/CoreAudio" '_AudioObjectGetPropertyData, _AudioDeviceCreateIOProcID, _AudioDeviceDestroyIOProcID, _AudioDeviceStart, _AudioDeviceStop'
imports AT "$FW/AudioToolbox.framework/Versions/A/AudioToolbox" \
  '_AudioQueueNewOutput, _AudioQueueAllocateBuffer, _AudioQueueEnqueueBuffer, _AudioQueueStart, _AudioQueueGetProperty, _AudioQueueSetProperty, _AudioQueueStop, _AudioQueueDispose'
"$CLANG" --target=x86_64-apple-macos11.0 -O2 -Wall -Wextra -ffreestanding -fno-builtin \
  -fno-stack-protector -nostdinc -c guest/audio/probe.c -o "$OUT/probe.o"
"$LD" -arch x86_64 -platform_version macos 11.0 11.0 -adhoc_codesign -no_fixup_chains \
  -undefined error -o "$OUT/audio-probe" "$OUT/probe.o" \
  "$OUT/System.tbd" "$OUT/CF.tbd" "$OUT/CA.tbd" "$OUT/AT.tbd"
echo "Built $OUT/audio-probe"
