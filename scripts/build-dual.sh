#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Optional companion pair for the dedicated login. The software fallback
# and the single-display guest executable are built and installed separately.
set -eu
cd "$(dirname "$0")/.."
scripts/build-kernel.sh --dual
scripts/build-session.sh --dual
dest=build/metal/kernel
mkdir -p "$dest"
install -m755 build/guest-session-dual/tuxintosh-session "$dest/loginwindow-dual"
install -m755 build/kernel/ikernel-dual "$dest/ikernel-dual"
