#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Exercise the actual pre-libc object and Qt supervisor without a guest.
set -euo pipefail
cd "$(dirname "$0")/.."
ulimit -c 0
symbols=$(nm -u build/kernel/CMakeFiles/start.dir/arch/x86_64/start.c.o | awk '{print $NF}')
[[ $symbols == _start ]] || { echo "Unexpected startup dependencies: $symbols" >&2; exit 1; }
build/kernel/p0probe
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
export HOME="$tmp" XDG_CONFIG_HOME="$tmp" QT_QPA_PLATFORM=offscreen
for mode in crash halt; do
    cat > "$tmp/kernel" <<'KERNEL'
#!/bin/sh
if [ "$MODE" = halt ]; then exit 72; fi
printf 'before crash' >&2
kill -SEGV $$
KERNEL
    chmod +x "$tmp/kernel"
    rc=0
    MODE=$mode timeout 10 build/bin/tuxintosh --kernel "$tmp/kernel" --shutdown-on-close \
        --scratch "$tmp/scratch" /test 2>"$tmp/log" || rc=$?
    if [[ $mode == crash ]]; then
        [[ $rc == 139 ]]
        grep -F 'before crash' "$tmp/scratch/boot.log"
        for log in "$tmp/log" "$tmp/scratch/boot.log"; do
            grep -F 'Tuxintosh kernel failure: terminated by signal 11' "$log"
        done
    else
        [[ $rc == 0 ]]
        if grep -q 'kernel failure' "$tmp/log"; then exit 1; fi
    fi
done
