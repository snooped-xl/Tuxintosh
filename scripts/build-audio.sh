#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Build the host player and x86_64 AudioServerPlugIn. No macOS SDK required.
set -eu
cd "$(dirname "$0")/.."
OUT=build/guest-audio-mac
case "${1:-}" in
  '') set -- ;;
  --diagnostics) OUT=build/guest-audio-mac-debug; set -- -DAPFELKERN_AUDIO_DIAGNOSTICS=1 ;;
  *) echo "usage: scripts/build-audio.sh [--diagnostics]" >&2; exit 2 ;;
esac
BUNDLE="$OUT/ApfelkernAudio.driver/Contents"
mkdir -p build/audio "$BUNDLE/MacOS"
# Use the Linux compiler for libpulse. CLANG and LD64 select the guest tools.
${CC:-cc} -O2 -Wall -Wextra audio/play.c -o build/audio/apfelkern-audio \
  $(pkg-config --cflags --libs libpulse-simple)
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
"$CLANG" "$@" --target=x86_64-apple-macos11.0 -O2 -Wall -Wextra -Wno-unused-parameter \
  -ffreestanding -fno-builtin -fno-stack-protector -nostdinc \
  -c guest/audio/idroid_audio.c -o "$OUT/audio.o"
"$LD" -arch x86_64 -bundle -platform_version macos 11.0 11.0 -adhoc_codesign \
  -no_fixup_chains -undefined error -o "$BUNDLE/MacOS/ApfelkernAudio" "$OUT/audio.o" \
  guest/audio/libSystem.tbd guest/audio/CoreFoundation.tbd
cp guest/audio/Info-mac.plist "$BUNDLE/Info.plist"
echo "Built build/audio/apfelkern-audio and $OUT/ApfelkernAudio.driver"
