#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the window, the stub kernel and the probe into build/bin.
set -e
cd "$(dirname "$0")/.."
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
cmake --build build
