#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# CPU only. Use the wire crate and compiler from a completed Linux Reims build.
# Pass its deps directory, or the specific rlib if several builds coexist.
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/../graphics/reims-vgpu" && pwd)
src="$root/crates/reims-vgpu/src/graphics"
lib=${1:-${CARGO_TARGET_DIR:-"$root/target"}/release/deps}
if [ -d "$lib" ]; then
    set -- "$lib"/libreims_vgpu_graphics-*.rlib
    if [ "$#" -ne 1 ]; then
        echo 'Multiple wire builds found. Pass one libreims_vgpu_graphics-*.rlib.' >&2
        exit 2
    fi
    lib=$1
fi
if [ ! -f "$lib" ]; then
    echo "Missing Reims wire library: $lib" >&2
    exit 2
fi

out=$(mktemp -d "${TMPDIR:-/tmp}/video-startup.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
ln -s "$src/nvidia/encode/startup.rs" "$out/startup.rs"
# Extract the two small host definitions and opening tests. The full test
# module depends on GPU fixtures that aren't part of a source distribution.
{
    echo 'use reims_vgpu_graphics::{ops::video::*,wire::*};'
    sed -n '/^pub(crate) struct EncodeFrame {/,/^}/p' "$src/video_host/encode.rs"
    echo 'mod startup;'
    awk '
        /^fn (settings|opening_frame)\(/ { emit=1 }
        /^fn apple_opening_/ && prev=="#[test]" { print prev; emit=1; tests++ }
        emit { print }
        /^}/ { emit=0 }
        { prev=$0 }
        END { if (tests<3 || emit) exit 1 }
    ' "$src/nvidia/encode/tests.rs"
} > "$out/check.rs"

RUSTUP_AUTO_INSTALL=0 "${RUSTC:-rustc}" --edition=2024 --test \
    -L "dependency=$(dirname -- "$lib")" --extern "reims_vgpu_graphics=$lib" \
    "$out/check.rs" -o "$out/check"
"$out/check"
