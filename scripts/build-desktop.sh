#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Optional integration pass after the base build. Never write into a guest.
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${MACSDK:-${SDKROOT:-}}
if [[ "$sdk" != /* || ! -f "$sdk/usr/lib/libSystem.tbd" ]]; then
    echo "Set MACSDK to the absolute path of an x86_64-capable macOS SDK." >&2
    exit 2
fi
if [[ -z ${LD64:-} && -n ${ANDROID_NDK:-} ]]; then
    export LD64="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld"
fi
export MACSDK=$sdk
desktop/build-host
desktop/portal/build "$PWD/build/metal/bin/linux-portal"
desktop/guest/build "$PWD/build/metal/driver"
SDKROOT="$sdk" guest/disk-opener/build.sh
driver="$PWD/build/metal/driver"
opener="Apfelkern Disk Image Opener.app/Contents"
install -D -m755 guest/disk-opener/build/apfelkern-disk "$driver/apfelkern-disk"
install -D -m644 "guest/disk-opener/$opener/Info.plist" "$driver/$opener/Info.plist"
install -D -m755 "guest/disk-opener/$opener/MacOS/ApfelkernDiskImageOpener" \
    "$driver/$opener/MacOS/ApfelkernDiskImageOpener"
echo "Built desktop components. See README.md to install them with macOS closed."
