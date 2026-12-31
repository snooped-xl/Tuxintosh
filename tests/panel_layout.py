#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the built shell with Qt's synthetic screens, no host desktop or kernel."""
import argparse
import json
import os
from pathlib import Path
import re
import select
import subprocess
import tempfile
import time


def check(binary, case, screens, expected, output=None):
    with tempfile.TemporaryDirectory(prefix="panel-layout-") as folder:
        layout = Path(folder) / "screens.json"
        layout.write_text(json.dumps({"screens": screens}))
        env = dict(HOME=folder, XDG_RUNTIME_DIR=folder, TUXINTOSH_SOFTWARE="1",
                   QT_QPA_PLATFORM=f"offscreen:configfile={layout}")
        args = [binary, "--no-start"]
        if output:
            args.extend(["--fullscreen-output", output])
        else:
            env["TUX_DUAL_DISPLAY"] = "1"
            args.append("--fullscreen-left")
        with subprocess.Popen(args, env=env, stderr=subprocess.PIPE) as child:
            log = b""
            try:
                deadline = time.monotonic() + 8
                while log.count(b"fullscreen geometry") < len(expected):
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not select.select([child.stderr], [], [], remaining)[0]:
                        raise RuntimeError(f"{case}: no fullscreen geometry, {log!r}")
                    chunk = os.read(child.stderr.fileno(), 4096)
                    if not chunk:
                        raise RuntimeError(f"{case}: shell exited early, {log!r}")
                    log += chunk
                child.terminate()  # SIGTERM follows the application close path.
                log += child.communicate(timeout=5)[1]
            finally:
                if child.poll() is None:
                    child.kill()
        lines = log.decode(errors="replace")
        targets = re.findall(r'fullscreen target "([^"]+)"', lines)
        geometry = re.findall(r'fullscreen geometry QRect\(([^)]+)\)', lines)
        fallback = "using one display" in lines
        if (child.returncode or sorted(targets) != sorted(expected) or
                sorted(geometry) != sorted(expected.values()) or
                fallback != (not output and len(expected) == 1)):
            raise RuntimeError(f"{case} failed (exit {child.returncode})\n{lines}")
        print(f"PASS {case}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, nargs="?", default=Path("build/bin/tuxintosh"))
    shell = parser.parse_args().binary.resolve(strict=True)
    left = dict(name="Left", x=0, y=0, width=640, height=480)
    right = dict(left, name="Right", x=640)
    first = {"Left": "0,0 640x480"}
    second = {"Right": "640,0 640x480"}
    check(shell, "launcher-selected output", [left, right], second, output="Right")
    check(shell, "reversed enumeration", [right, left], first | second)
    check(shell, "single screen", [left], first)
    check(shell, "different sizes", [left, dict(right, height=400)], first)
    check(shell, "vertical offset", [left, dict(right, y=20)], first)
    check(shell, "noncontiguous", [left, dict(right, x=660)], first)
