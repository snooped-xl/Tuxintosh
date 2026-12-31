#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Adjust internal laptop display brightness via systemd-logind (no sudo)."""
import argparse
from pathlib import Path
import subprocess
import sys

BACKLIGHT_DIR = Path("/sys/class/backlight")


def find_backlight(root=BACKLIGHT_DIR):
    """Return the preferred backlight sysfs directory, or None."""
    try:
        entries = sorted(p for p in Path(root).iterdir() if p.is_dir())
    except OSError:
        return None
    if not entries:
        return None
    # Prefer firmware/platform/raw GPU backlights cleanly when multiple exist.
    order = {"raw": 0, "platform": 1, "firmware": 2}
    def rank(entry):
        try:
            kind = (entry / "type").read_text().strip()
        except OSError:
            kind = ""
        return (order.get(kind, 3), entry.name)
    return min(entries, key=rank)


def read_brightness(root=BACKLIGHT_DIR):
    """Return (device_name, current_raw, max_raw, percent) or None."""
    dev = find_backlight(root)
    if dev is None:
        return None
    try:
        max_val = int((dev / "max_brightness").read_text().strip())
        cur_val = int((dev / "brightness").read_text().strip())
    except (OSError, ValueError):
        return None
    if max_val <= 0:
        return None
    cur_val = max(0, min(max_val, cur_val))
    pct = round(cur_val * 100 / max_val)
    return dev.name, cur_val, max_val, pct


def clamp_raw_for_percent(pct, max_val, min_percent=1):
    clamped = max(min_percent, min(100, int(round(pct))))
    raw = round(clamped * max_val / 100)
    return max(1 if max_val >= 20 and min_percent > 0 else 0, min(max_val, raw))


def set_raw_brightness(device_name, raw_value):
    """Set backlight raw value via systemd-logind D-Bus SetBrightness."""
    raw_value = max(0, int(raw_value))
    try:
        res = subprocess.run(
            [
                "/usr/bin/busctl", "call",
                "org.freedesktop.login1",
                "/org/freedesktop/login1/session/auto",
                "org.freedesktop.login1.Session",
                "SetBrightness", "ssu",
                "backlight", str(device_name), str(raw_value),
            ],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=2,
        )
        return res.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def set_percent(pct, root=BACKLIGHT_DIR):
    info = read_brightness(root)
    if info is None:
        return None
    name, _, max_val, _ = info
    raw = clamp_raw_for_percent(pct, max_val, min_percent=1)
    if not set_raw_brightness(name, raw):
        return None
    return round(raw * 100 / max_val)


def step_percent(delta, root=BACKLIGHT_DIR):
    info = read_brightness(root)
    if info is None:
        return None
    name, _, max_val, cur_pct = info
    target = max(2, min(100, cur_pct + int(delta)))
    raw = clamp_raw_for_percent(target, max_val, min_percent=2)
    if not set_raw_brightness(name, raw):
        return None
    return round(raw * 100 / max_val)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("get", help="print current brightness percentage")
    p_set = sub.add_parser("set", help="set brightness to an integer percentage (1..100)")
    p_set.add_argument("percent", type=int)
    p_step = sub.add_parser("step", help="adjust brightness by a signed percentage delta")
    p_step.add_argument("delta", type=int)
    args = parser.parse_args()
    if args.cmd == "get":
        info = read_brightness()
        if info is None:
            return 1
        print(info[3])
        return 0
    if args.cmd == "set":
        res = set_percent(args.percent)
        return 0 if res is not None else 1
    res = step_percent(args.delta)
    return 0 if res is not None else 1


if __name__ == "__main__":
    raise SystemExit(main())
