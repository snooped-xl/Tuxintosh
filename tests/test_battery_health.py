# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import plistlib
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BATTERY = runpy.run_path(str(ROOT / "scripts/host-battery.py"))


class TestBatteryHealth(unittest.TestCase):
    def test_clear_stale_battery_warning_removes_only_synthetic_serial(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            prefs = root / "Library/Preferences"
            prefs.mkdir(parents=True)
            pl = prefs / "com.apple.PowerManagement.1234.plist"
            pl.write_bytes(plistlib.dumps({
                "BatteryWarn": {"TUXBATTERY001": 1798563905, "OTHERBAT": 1798563999},
                "KeepKey": True,
            }, fmt=plistlib.FMT_BINARY))
            self.assertEqual(BATTERY["clear_stale_battery_warning"](root), 1)
            loaded = plistlib.loads(pl.read_bytes())
            self.assertEqual(loaded, {"BatteryWarn": {"OTHERBAT": 1798563999}, "KeepKey": True})
            pl.write_bytes(plistlib.dumps({
                "BatteryWarn": {"TUXBATTERY001": 1798563905, "F8Y60110001TUX001": 1798563906},
                "KeepKey": True,
            }, fmt=plistlib.FMT_BINARY))
            self.assertEqual(BATTERY["clear_stale_battery_warning"](root), 1)
            self.assertEqual(plistlib.loads(pl.read_bytes()), {"KeepKey": True})

    def test_clear_stale_battery_warning_strips_invalid_bdc_rows(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bdc = root / "var/db/Battery/BDC"
            bdc.mkdir(parents=True)
            csv_file = bdc / "BDC_Daily_version3.0_2026-12-29_17:05:06.csv"
            csv_file.write_text(
                "TimeStamp,CycleCount,NominalChargeCapacity\n"
                "2026-12-29 17:05:06,0,-1\n"
                "2026-12-31 12:00:00,1,5395\n",
                encoding="utf-8",
            )
            self.assertEqual(BATTERY["clear_stale_battery_warning"](root), 1)
            self.assertEqual(
                csv_file.read_text(encoding="utf-8"),
                "TimeStamp,CycleCount,NominalChargeCapacity\n"
                "2026-12-31 12:00:00,1,5395\n",
            )

    def test_iokit_modern_bhm_nvram_seed_includes_intel_ncc_fields(self):
        src = (ROOT / "kernel/iokit.cpp").read_text(encoding="utf-8")
        for needle in (
            "735B3B05-2634-4253-9DB8-5A048B418E3D:battery-health",
            '\\"Battery Service State\\":0',
            '\\"Battery Service Flags\\":0',
            '\\"ncc\\":96',
            '\\"nccAlt\\":96',
            '\\"nccAvg\\":96',
            '\\"nccAvgAlt\\":96',
            '\\"fccDaySampleAvg\\":96',
            '\\"fccDaySampleAvgAlt\\":96',
            '\\"seed0\\":96',
            '\\"seed1\\":96',
        ):
            self.assertIn(needle, src)


if __name__ == "__main__":
    unittest.main()
