#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic tests for host-battery.py sysfs parsing and wire encoding."""
import importlib.machinery
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("host_battery", str(ROOT / "scripts/host-battery.py"))
spec = importlib.util.spec_from_loader("host_battery", loader)
battery = importlib.util.module_from_spec(spec)
loader.exec_module(battery)


class TestHostBattery(unittest.TestCase):
    def test_sysfs_report_and_encoding(self):
        with tempfile.TemporaryDirectory() as tmp:
            sysfs = Path(tmp)
            self.assertFalse(battery.has_system_battery(sysfs))
            # Peripheral device battery must be ignored.
            mouse = sysfs / "hidpp_battery_0"
            mouse.mkdir()
            (mouse / "type").write_text("Battery\n")
            (mouse / "scope").write_text("Device\n")
            self.assertFalse(battery.has_system_battery(sysfs))
            # System battery + AC adapter.
            bat = sysfs / "BAT1"
            bat.mkdir()
            (bat / "type").write_text("Battery\n")
            (bat / "present").write_text("1\n")
            (bat / "status").write_text("Not charging\n")
            (bat / "capacity").write_text("61\n")
            (bat / "charge_now").write_text("3291000\n")
            (bat / "charge_full").write_text("5381000\n")
            (bat / "voltage_now").write_text("15917000\n")
            (bat / "current_now").write_text("0\n")
            (bat / "cycle_count").write_text("42\n")
            ac = sysfs / "ACAD"
            ac.mkdir()
            (ac / "type").write_text("Mains\n")
            (ac / "online").write_text("1\n")

            self.assertTrue(battery.has_system_battery(sysfs))
            rep = battery.read_battery_report(sysfs)
            self.assertEqual(rep["percent"], 61)
            self.assertEqual(rep["status"], 4)
            self.assertEqual(rep["plugged"], 1)
            self.assertEqual(rep["present"], 1)
            self.assertEqual(rep["voltage"], 15917)
            self.assertEqual(rep["charge"], 3291)
            self.assertEqual(rep["cycles"], 42)
            wire = battery.encode_report(rep)
            self.assertEqual(len(wire), 40)
            magic, pct, st, plug = struct.unpack_from("<I3i", wire)
            self.assertEqual((magic, pct, st, plug), (battery.BATTERY_MAGIC, 61, 4, 1))


if __name__ == "__main__":
    unittest.main()
