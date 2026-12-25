#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds tools/fwprep (Go, with cgo for LZFSE) for this machine into build/host/fwprep.
# From iDroid's scripts/build-fwprep.sh, without the Android build.
set -e
cd "$(dirname "$0")/.."
command -v go >/dev/null || { echo "build-fwprep.sh: needs Go (tools/fwprep/go.mod)" >&2; exit 1; }
ROOT="$(pwd)"
mkdir -p build/host
# lzfse's headers warn under clang; the warnings are not ours.
quiet() { grep -v -e "__packed" -e "cdefs.h" -e "^# github.com/blacktop/lzfse-cgo" || true; }
rm -f build/host/fwprep
(cd tools/fwprep && CGO_ENABLED=1 go build -trimpath -o "$ROOT/build/host/fwprep" . 2>&1 | quiet)
[ -f build/host/fwprep ] || { echo "build-fwprep.sh: the build failed" >&2; exit 1; }
