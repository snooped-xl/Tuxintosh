#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Test the packaged assistant with disposable helpers, no firmware or network.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d "$PWD/build/setup-test.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export QT_QPA_PLATFORM=offscreen HOME="$tmp" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/data"
bin="$tmp/build/runtime/bin"
mkdir -p "$bin" "$tmp/graphics/guest" "$tmp/build/guest-audio-mac/ApfelkernAudio.driver"
cp build/bin/tuxintosh "$bin"
touch "$bin/tuxintosh-session" "$tmp/package" "$tmp/graphics/guest/extract_guest.py"
cat >"$bin/fwprep" <<'TOOL'
#!/bin/sh
set -eu
test "$2" = -root
if [ "$1" = intel ]; then mkdir "$3"; fi
if [ "$1" = "${FAIL:-}" ]; then echo "driver failed" >&2; exit 1; fi
echo "$1" >>"$3/steps"
TOOL
chmod +x "$bin/fwprep"
setup_guest() {
    timeout 15 "$bin/tuxintosh" --test-setup "$tmp/guest" --test-setup-package "$tmp/package"
}
mkdir -p "$tmp/guest/root.part"
touch "$tmp/guest/root.part/unrelated"
if FAIL=audio setup_guest; then exit 1; fi
[[ ! -e "$tmp/guest/root" && -f "$tmp/guest/root.part/unrelated" ]]
setup_guest
diff -u <(printf 'intel\nmetal\naudio\n') "$tmp/guest/root/steps"
mv "$tmp/guest" "$tmp/first"
mkdir -p "$tmp/desktop/guest" "$tmp/build/metal/"{bin/linux-portal,driver}
touch "$tmp/build/metal/"{bin/linux-portal/SurfaceHost,bin/linux-apps,driver/TuxMetadata}
cat >"$tmp/desktop/guest/install.py" <<'TOOL'
from pathlib import Path
import sys
root = Path(sys.argv[sys.argv.index("--root") + 1])
assert root.name == "root.part" and not (root.parent.parent / "root").exists()
with (root / "steps").open("a") as f:
    print("desktop", file=f)
TOOL
setup_guest
diff -u <(printf 'intel\nmetal\naudio\ndesktop\n') "$tmp/guest/root/steps"
