#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# No Mac, GPU or physical display. Keep the fixture off the host network.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d "${TMPDIR:-/tmp}/panel-receive.XXXXXX")
trap 'rm -rf "$out"' EXIT
"$(pkg-config --variable=libexecdir Qt6Core)/moc" shell/PanelLink.h -o "$out/moc.cpp"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -fPIC -Ishell -Ilink tests/panel_receive.cpp \
    shell/PanelLink.cpp "$out/moc.cpp" $(pkg-config --cflags --libs Qt6Core Qt6Gui Qt6Network) \
    -Wl,--wrap=recv -o "$out/test"
for mode in 010 000 001 101; do
    pair=${mode#?}
    paired=${mode%??}
    buffered=${pair%?}
    shared=${pair#?}
    bwrap --unshare-all --new-session --die-with-parent --clearenv \
        --ro-bind /usr /usr --symlink usr/lib /lib --symlink usr/lib64 /lib64 \
        --proc /proc --dev /dev --tmpfs /tmp --ro-bind "$out/test" /test \
        --setenv TUX_PANEL_PAIR "$paired" --setenv TUX_PANEL_SHARED "$shared" --setenv TUX_PANEL_BUFFERED "$buffered" -- /test
done
"${CXX:-c++}" -std=c++20 -Wall -Wextra -fPIC -Ishell -Ilink tests/panel_gpu_receive.cpp \
    shell/PanelLink.cpp "$out/moc.cpp" $(pkg-config --cflags --libs Qt6Core Qt6Gui Qt6Network) \
    -o "$out/gpu-test"
timeout 10s bwrap --unshare-all --new-session --die-with-parent --clearenv \
    --ro-bind /usr /usr --symlink usr/lib /lib --symlink usr/lib64 /lib64 \
    --proc /proc --dev /dev --tmpfs /tmp --ro-bind "$out/gpu-test" /test \
    --setenv TUX_PANEL_GPU 1 --setenv TUX_PANEL_PAIR 1 --setenv TUX_PANEL_SHARED 1 -- /test
