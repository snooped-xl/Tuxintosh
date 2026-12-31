#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
if (( $# > 1 )) || [[ $# == 1 && $1 != --dual ]]; then
    echo "Usage: $0 [--dual]" >&2
    exit 2
fi
cd "$(dirname "$0")/.."
if [[ -z ${LD64:-} && -n ${ANDROID_NDK:-} ]]; then
    export LD64="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld"
fi
scripts/build.sh
scripts/build-kernel.sh
scripts/build-fwprep.sh
scripts/build-session.sh
guest/settings-donor/build-nosdk.sh
scripts/build-audio.sh
if [ -n "${SDKROOT:-}" ] && [ -r "$SDKROOT/usr/lib/libSystem.tbd" ]; then
  guest/disk-opener/build.sh
else
  guest/disk-opener/build-nosdk.sh
fi
mkdir -p graphics/{bin,lib} build/runtime/bin build/runtime/kernel build/metal/{bin,lib,kernel}
graphics/build-lib.sh
graphics/linux-host/build.sh
install -m755 build/bin/tuxintosh build/runtime/bin/tuxintosh
install -m755 build/kernel/ikernel build/runtime/kernel/ikernel
install -m755 build/kernel/ikernel build/metal/kernel/ikernel
install -m755 build/host/fwprep build/runtime/bin/fwprep
install -m755 build/guest-session/tuxintosh-session build/runtime/bin/tuxintosh-session
install -m755 guest/settings-donor/build/settings-donor build/runtime/bin/tuxintosh-settings-search
install -m755 build/audio/tuxintosh-audio build/metal/bin/tuxintosh-audio
install -m755 graphics/linux-host/bin/gpu-host build/metal/bin/gpu-host
install -m755 graphics/bin/reims-vgpu-compile build/metal/bin/reims-vgpu-compile
install -m755 graphics/lib/libreims_vgpu.so build/metal/lib/libreims_vgpu.so
install -m755 build/host/fwprep audio/microphone.py build/metal/bin/
install -m755 scripts/{pc-inventory.py,host-connectivity.py,host-battery.py,host-brightness.py,disk-images.py,usb_volumes.py} build/metal/bin/
if [[ ${1:-} == --dual ]]; then
    scripts/build-dual.sh
fi
if [[ -n ${MACSDK:-} ]]; then
    scripts/build-desktop.sh
fi
echo "Built. Run scripts/install-desktop.py to add the launcher."
