#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stream Linux laptop battery telemetry to ikernel's --battery-socket."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import signal
import socket
import struct
import sys
import time

BATTERY_MAGIC = 0x54424449  # 'IDBT'
STATUS_MAP = {
    "Charging": 2,
    "Discharging": 3,
    "Not charging": 4,
    "Full": 5,
}
DEFAULT_SYSFS = Path("/sys/class/power_supply")


def _read_text(path):
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return None


def _read_int(path):
    text = _read_text(path)
    if text is None:
        return None
    try:
        return int(text)
    except ValueError:
        return None


def find_power_supplies(sysfs=DEFAULT_SYSFS):
    """Return (battery_dir, mains_dirs) discovered under /sys/class/power_supply."""
    batteries = []
    mains = []
    try:
        entries = sorted(Path(sysfs).iterdir())
    except OSError:
        return None, []
    for entry in entries:
        if not entry.is_dir():
            continue
        kind = _read_text(entry / "type")
        if kind == "Battery":
            # Skip HID peripheral batteries (headsets, mice) — only system batteries.
            scope = _read_text(entry / "scope")
            if scope and scope.lower() == "device":
                continue
            batteries.append(entry)
        elif kind == "Mains":
            mains.append(entry)
    return (batteries[0] if batteries else None), mains


def has_system_battery(sysfs=DEFAULT_SYSFS):
    bat, _ = find_power_supplies(sysfs)
    return bat is not None


def read_battery_report(sysfs=DEFAULT_SYSFS):
    """Read Linux sysfs battery state as a dict matching idroid::battery::Report."""
    bat, mains = find_power_supplies(sysfs)
    if bat is None:
        return None

    present_raw = _read_int(bat / "present")
    present = 0 if present_raw == 0 else 1

    cap = _read_int(bat / "capacity")
    charge_now = _read_int(bat / "charge_now")
    charge_full = _read_int(bat / "charge_full")
    energy_now = _read_int(bat / "energy_now")
    energy_full = _read_int(bat / "energy_full")
    if cap is None:
        if charge_now is not None and charge_full and charge_full > 0:
            cap = round(charge_now * 100 / charge_full)
        elif energy_now is not None and energy_full and energy_full > 0:
            cap = round(energy_now * 100 / energy_full)
        else:
            cap = 100
    percent = max(0, min(100, int(cap)))

    status_text = _read_text(bat / "status") or ""
    status = STATUS_MAP.get(status_text, 1)

    ac_online = False
    for ac in mains:
        if _read_int(ac / "online") == 1:
            ac_online = True
            break
    if not mains and status in (2, 4, 5):
        ac_online = True
    plugged = 1 if ac_online else 0

    temp = _read_int(bat / "temp")
    if temp is None:
        temp = 250  # 25.0 C fallback when ACPI EC doesn't expose temperature
    temp = max(-2731, min(2000, temp))

    voltage_uv = _read_int(bat / "voltage_now")
    voltage_mv = max(0, min(100000, (voltage_uv // 1000) if voltage_uv is not None else 0))

    current_ua = _read_int(bat / "current_now")
    if current_ua is not None:
        current_ma = current_ua // 1000
    else:
        power_uw = _read_int(bat / "power_now")
        if power_uw is not None and voltage_mv > 0:
            current_ma = power_uw // voltage_mv
        else:
            current_ma = 0
    if status == 3 and current_ma > 0:
        current_ma = -current_ma
    elif status == 2 and current_ma < 0:
        current_ma = -current_ma
    current_ma = max(-100000, min(100000, current_ma))

    if charge_now is not None and charge_now >= 0:
        charge_mah = charge_now // 1000
    elif energy_now is not None and energy_now >= 0 and voltage_mv > 0:
        charge_mah = energy_now // voltage_mv
    else:
        charge_mah = -1

    cycles = _read_int(bat / "cycle_count")
    if cycles is None or cycles < 0:
        cycles = -1

    return {
        "percent": percent,
        "status": status,
        "plugged": plugged,
        "present": present,
        "temperature": temp,
        "voltage": voltage_mv,
        "current": current_ma,
        "charge": charge_mah,
        "cycles": cycles,
    }


def encode_report(report):
    return struct.pack(
        "<I9i",
        BATTERY_MAGIC,
        report["percent"],
        report["status"],
        report["plugged"],
        report["present"],
        report["temperature"],
        report["voltage"],
        report["current"],
        report["charge"],
        report["cycles"],
    )


SYNTHETIC_SERIALS = ("TUXBATTERY001", "F8Y60110001TUX001")


def clear_stale_battery_warning(root, serial=None):
    """Remove persisted powerd BatteryWarn entries and invalid BDC rows.

    Earlier builds reported iOS-style MaxCapacity=100 alongside DesignCapacity
    in mAh, or an unparseable 13-char serial, causing x86_64 powerd to latch a
    false 'Service Recommended' warning in com.apple.PowerManagement.<UUID>.plist
    and invalid '-1' NominalChargeCapacity rows in /var/db/Battery/BDC.
    """
    serials = (serial,) if serial is not None else SYNTHETIC_SERIALS
    root = Path(root)
    prefs = root / "Library/Preferences"
    cleaned = 0
    if prefs.is_dir():
        for path in prefs.glob("com.apple.PowerManagement.*.plist"):
            if path.is_symlink() or not path.is_file():
                continue
            try:
                data = plistlib.loads(path.read_bytes())
            except Exception:
                continue
            if not isinstance(data, dict):
                continue
            warn = data.get("BatteryWarn")
            if not isinstance(warn, dict) or not any(s in warn for s in serials):
                continue
            warn = dict(warn)
            for s in serials:
                warn.pop(s, None)
            if warn:
                data["BatteryWarn"] = warn
            else:
                data.pop("BatteryWarn", None)
            try:
                raw = plistlib.dumps(data, fmt=plistlib.FMT_BINARY)
                tmp = path.with_name(f".{path.name}.tmp.{os.getpid()}")
                fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644)
                try:
                    os.fchmod(fd, 0o644)
                    os.write(fd, raw)
                finally:
                    os.close(fd)
                os.replace(tmp, path)
                cleaned += 1
            except OSError:
                try:
                    tmp.unlink()
                except OSError:
                    pass
    bdc = root / "var/db/Battery/BDC"
    if bdc.is_dir() and not bdc.is_symlink():
        for csv_path in bdc.glob("BDC_Daily_*.csv"):
            if csv_path.is_symlink() or not csv_path.is_file():
                continue
            try:
                lines = csv_path.read_text(encoding="utf-8", errors="replace").splitlines(keepends=True)
            except OSError:
                continue
            filtered = [ln for ln in lines if not ln.rstrip().endswith(",-1")]
            if len(filtered) == len(lines):
                continue
            try:
                tmp = csv_path.with_name(f".{csv_path.name}.tmp.{os.getpid()}")
                fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
                try:
                    os.write(fd, "".join(filtered).encode("utf-8"))
                finally:
                    os.close(fd)
                os.replace(tmp, csv_path)
                cleaned += 1
            except OSError:
                try:
                    tmp.unlink()
                except OSError:
                    pass
    return cleaned


def parent_alive(pid):
    if not pid or pid <= 1:
        return True
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def stream(sock_path, watch_pid=None, interval=5.0, sysfs=DEFAULT_SYSFS):
    stop = False

    def handle_stop(sig, frame):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGTERM, handle_stop)
    signal.signal(signal.SIGINT, handle_stop)

    while not stop and parent_alive(watch_pid):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(str(sock_path))
        except OSError:
            sock.close()
            time.sleep(0.05)
            continue
        try:
            last_sent = None
            last_time = 0.0
            while not stop and parent_alive(watch_pid):
                rep = read_battery_report(sysfs)
                if rep is not None:
                    now = time.monotonic()
                    if rep != last_sent or (now - last_time) >= interval:
                        sock.sendall(encode_report(rep))
                        last_sent = rep
                        last_time = now
                time.sleep(1.0)
        except OSError:
            pass
        finally:
            sock.close()
            if not stop:
                time.sleep(0.2)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", help="Unix socket path served by ikernel --battery-socket")
    parser.add_argument("--watch-pid", type=int, default=0, help="exit when this parent PID exits")
    parser.add_argument("--interval", type=float, default=5.0, help="heartbeat interval in seconds")
    parser.add_argument("--once", action="store_true", help="print one JSON reading and exit")
    args = parser.parse_args()
    if args.once:
        rep = read_battery_report()
        if rep is None:
            return 1
        print(json.dumps(rep))
        return 0
    if not args.socket:
        parser.error("--socket is required unless --once is given")
    return stream(args.socket, watch_pid=args.watch_pid, interval=args.interval)


if __name__ == "__main__":
    raise SystemExit(main())
