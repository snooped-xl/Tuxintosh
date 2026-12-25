#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")"
IDROID=${IDROID:-../idroid-host}
APFELKERN=${APFELKERN:-../..}
RVG=${RVG:-../reims-vgpu}
CXX=${CXX:-g++}
mkdir -p build bin lib
case ${1:-} in
    --object-only|--link-only|'') ;;
    *) echo 'Usage: build.sh [--object-only | --link-only]' >&2; exit 2 ;;
esac
if [[ ${1:-} != --link-only ]]; then
    python3 prepare.py "$IDROID/gpu-host.cpp" build/gpu-host.cpp
    "$CXX" -std=c++20 -pthread -O2 -g -fPIE -Wall -Wextra -Wno-unused-parameter \
        -I. -I"$APFELKERN/kernel" -I"$IDROID" \
        -I"$RVG/crates/reims-vgpu-graphics/include" -I"$RVG/crates/reims-vgpu-c/include" \
        -I"$RVG/guest/kext/src" -c build/gpu-host.cpp -o build/gpu-host.o
fi
file build/gpu-host.o
nm -u build/gpu-host.o | awk '$NF ~ /^rvg_/ {print $NF}' | sort -u > build/required-symbols.txt
cat build/required-symbols.txt
if [[ ${1:-} == --object-only ]]; then exit 0; fi
nm -D --defined-only ../lib/libreims_vgpu.so | awk '{print $NF}' | sort -u > build/exports.txt
missing=$(comm -23 build/required-symbols.txt build/exports.txt)
if [[ -n "$missing" ]]; then echo "Missing Reims exports: $missing" >&2; exit 1; fi
ln -sfn ../../lib/libreims_vgpu.so lib/libreims_vgpu.so
ln -sfn ../../bin/reims-vgpu-compile bin/reims-vgpu-compile
"$CXX" -pie -pthread build/gpu-host.o -Llib -lreims_vgpu -ldl -lm \
    -Wl,-z,now,-z,relro,-rpath,'$ORIGIN/../lib' -o bin/gpu-host
bin/gpu-host --help
