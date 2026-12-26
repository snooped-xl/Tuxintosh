#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ -z ${LD64:-} && -n ${ANDROID_NDK:-} ]]; then
    export LD64="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld"
fi
scripts/build.sh
scripts/build-kernel.sh
scripts/build-fwprep.sh
scripts/build-session.sh
scripts/build-audio.sh
mkdir -p graphics/{bin,lib} build/runtime/bin build/runtime/kernel build/metal/{bin,lib,kernel}
graphics/build-lib.sh
graphics/linux-host/build.sh
install -m755 build/bin/apfelkern build/runtime/bin/apfelkern
install -m755 build/kernel/ikernel build/runtime/kernel/ikernel
install -m755 build/kernel/ikernel build/metal/kernel/ikernel
install -m755 build/host/fwprep build/runtime/bin/fwprep
install -m755 build/guest-session/apfelkern-session build/runtime/bin/apfelkern-session
install -m755 build/audio/apfelkern-audio build/metal/bin/apfelkern-audio
install -m755 graphics/linux-host/bin/gpu-host build/metal/bin/gpu-host
install -m755 graphics/bin/reims-vgpu-compile build/metal/bin/reims-vgpu-compile
install -m755 graphics/lib/libreims_vgpu.so build/metal/lib/libreims_vgpu.so
install -m755 build/host/fwprep audio/microphone.py build/metal/bin/
install -m755 scripts/{pc-inventory.py,host-connectivity.py,disk-images.py} build/metal/bin/
echo "Built. Run scripts/install-desktop.py to add the launcher."
