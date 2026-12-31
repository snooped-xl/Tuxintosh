#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Non-privileged CLI checks for scripts/setup-standalone-de.sh."""
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts/setup-standalone-de.sh"


class TestStandaloneDESetup(unittest.TestCase):
    def test_help_and_unknown_option(self):
        res = subprocess.run([str(SCRIPT), "--help"], capture_output=True, text=True, check=False)
        self.assertEqual(res.returncode, 0)
        self.assertIn("--check", res.stdout)
        self.assertIn("--remove", res.stdout)
        self.assertIn("docs/standalone-de.md", res.stdout)

        bad = subprocess.run([str(SCRIPT), "--bogus-flag"], capture_output=True, text=True, check=False)
        self.assertEqual(bad.returncode, 2)
        self.assertIn("unknown option", bad.stderr)

    def test_check_mode_reports_status_without_modifying_system(self):
        res = subprocess.run([str(SCRIPT), "--check"], capture_output=True, text=True, check=False)
        self.assertIn("Connected displays:", res.stdout)
        self.assertIn("Display manager:", res.stdout)
        self.assertIn("Greeter entry:", res.stdout)


if __name__ == "__main__":
    unittest.main()
