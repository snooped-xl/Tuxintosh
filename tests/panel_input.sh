#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Standalone Qt test with no kernel, guest, host display, network or application build.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d "${TMPDIR:-/tmp}/panel-input.XXXXXX")
trap 'rm -rf "$out"' EXIT
unset TUX_SESSION_DIR DISPLAY WAYLAND_DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS
export TMPDIR="$out" HOME="$out" XDG_RUNTIME_DIR="$out" XDG_CACHE_HOME="$out/cache"
export XDG_CONFIG_HOME="$out/config" QT_QPA_PLATFORM=offscreen QT_SCALE_FACTOR=1
export TUXINTOSH_SOFTWARE=1 QT_ACCESSIBILITY=0
moc="$(pkg-config --variable=libexecdir Qt6Core)/moc"
for name in PanelView PanelLink GpuPanel; do
    "$moc" "shell/$name.h" -o "$out/moc_$name.cpp"
done
"$moc" tests/panel_input.cpp -o "$out/panel_input.moc"
"${CXX:-c++}" -std=c++20 -fPIC -Wall -Wextra -I"$out" -Ishell -Ilink \
    tests/panel_input.cpp shell/PanelView.cpp shell/HostCapture.cpp shell/RelativeInput.cpp shell/GpuPanel.cpp "$out"/moc_*.cpp \
    $(pkg-config --cflags --libs Qt6Widgets Qt6Network Qt6OpenGLWidgets Qt6OpenGL Qt6Test xcb xcb-xinput) \
    -o "$out/test"
"$out/test"
