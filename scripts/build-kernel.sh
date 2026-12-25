#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the kernel side (kernel/CMakeLists.txt) for x86_64 with the Android NDK into
# build/kernel. Set ANDROID_NDK to the NDK's folder if it is not found.
set -e
cd "$(dirname "$0")/.."
if [ -z "$ANDROID_NDK" ]; then
  for sdk in "$ANDROID_HOME" "$HOME/tools/android-sdk" "$HOME/Android/Sdk" "$HOME/dev/env/android-sdk"; do
    [ -d "$sdk/ndk" ] || continue
    ANDROID_NDK="$sdk/ndk/$(ls "$sdk/ndk" | grep -E '^[0-9]+\.' | sort -V | tail -1)"
    break
  done
fi
[ -f "$ANDROID_NDK/build/cmake/android.toolchain.cmake" ] || {
  echo "build-kernel.sh: no Android NDK found. Set ANDROID_NDK." >&2
  exit 1
}
cmake -S kernel -B build/kernel -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-33 >/dev/null
cmake --build build/kernel
