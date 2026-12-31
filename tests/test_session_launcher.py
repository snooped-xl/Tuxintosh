#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the controller/launcher boundary with synthetic displays and files."""
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
OUTPUTS = runpy.run_path(str(ROOT / "session/displays.py"))
LOGIN = dict(TUX_PRIVATE_BUS="1", XDG_SESSION_DESKTOP="Tuxintosh",
             XDG_SESSION_TYPE="wayland", WAYLAND_DISPLAY="fixture",
             HYPRLAND_INSTANCE_SIGNATURE="fixture")


class Launcher(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.launch = runpy.run_path(str(ROOT / "scripts/tuxintosh-launch"))["main"]
        self.api = self.launch.__globals__
        self.api.update(STATE=self.root, DEFAULT_ROOT=self.root / "guest",
                        DUAL_KERNEL=self.root / "ikernel-dual",
                        DUAL_LOGIN=self.root / "loginwindow-dual",
                        already_running=Mock(return_value=False), note=Mock(),
                        launch_monitor=Mock(side_effect=AssertionError("unexpected host probe")),
                        detect_display_mode=Mock(side_effect=AssertionError("unexpected RandR query")))
        for name in ("DUAL_KERNEL", "DUAL_LOGIN"):
            self.api[name].touch(mode=0o700)

    def choose(self, env, screens, extra=()):
        result = {}

        def intercept(args, monitor, lock):
            with lock:
                child = {"TUX_DUAL_DISPLAY": "1"}
                kernel = self.api["metal_kernel"](args, child)
                result.update(kernel=kernel, monitor=monitor, size=args.size, hz=args.rate,
                              dual=child.get("TUX_DUAL_DISPLAY"))
                return 0

        self.api["supervise"] = intercept
        argv = ["launcher", *OUTPUTS["arguments"](screens), *extra]
        with patch.dict(os.environ, env, clear=True), patch.object(sys, "argv", argv):
            self.assertEqual(self.launch(), 0)
        return result

    def test_dual_kernel_and_shared_rate(self):
        screen = OUTPUTS["Screen"]
        pair = [screen("DP-3", 2560, 1440, 120, 0, 0),
                screen("HDMI-A-2", 2560, 1440, 75, 2560, 0)]
        actual = self.choose(LOGIN, pair)
        self.assertEqual(actual, dict(kernel=self.api["DUAL_KERNEL"], monitor="DP-3",
                                      size="2560x1440", hz=75, dual="1"))
        self.assertIsNone(self.choose(LOGIN, pair, ["--apps-only"])["dual"])
        self.api["DUAL_LOGIN"].unlink()
        fallback = self.choose(LOGIN, pair)
        self.assertEqual(fallback["kernel"], self.api["KERNEL"])
        self.assertIsNone(fallback["dual"])

    def test_wayland_recovery_never_probes_stale_x11(self):
        result = self.choose(dict(LOGIN, TUX_RECOVER_WAYLAND="1", DISPLAY=":dead"), [])
        self.assertEqual((result["size"], result["hz"], result["dual"]), ("1920x1080", 60, None))

    def test_normal_app_does_not_inherit_dual(self):
        self.api["launch_monitor"] = Mock(return_value="HDMI-A-2")
        result = self.choose({"TUX_DUAL_DISPLAY": "1"}, [])
        self.assertEqual(result["monitor"], "HDMI-A-2")
        self.assertIsNone(result["dual"])

    def test_settings_search_failure_allows_every_display_mode(self):
        root = self.api["DEFAULT_ROOT"]
        (root / "sbin").mkdir(parents=True)
        (root / "sbin/launchd").touch()
        self.api.update(launch_monitor=lambda: None, ensure_settings_search=Mock(return_value=False))
        for flags in ([], ["--apps-only"], ["--display-only"], ["--software"]):
            with self.subTest(flags=flags):
                self.choose({}, [], flags)
                self.api["ensure_settings_search"].assert_called_once_with(root)
                self.api["ensure_settings_search"].reset_mock()

    def test_first_boot_reselects_drivers_only_after_publication(self):
        def setup(args, monitor, lock):
            with lock:
                launchd = self.api["DEFAULT_ROOT"] / "sbin/launchd"
                launchd.parent.mkdir(parents=True, exist_ok=True)
                launchd.touch()
                return 75

        self.api.update(supervise=setup, launch_monitor=lambda: None, ensure_settings_search=Mock())
        argv = ["launcher", "--size", "1920x1080", "--rate", "120"]
        with patch.object(sys, "argv", argv), patch.object(os, "execv") as restart:
            self.launch()
            self.api["ensure_settings_search"].assert_not_called()
            restart.assert_called_once_with(sys.executable, [sys.executable, "-I", *argv])
            restart.reset_mock()
            self.assertEqual(self.launch(), 75)
            self.api["ensure_settings_search"].assert_called_once_with(self.api["DEFAULT_ROOT"])
            restart.assert_not_called()

    def test_existing_dual_boot_blocks_reentry(self):
        proc = self.root / "proc" / "12"
        proc.mkdir(parents=True)
        (proc / "exe").symlink_to(self.root / "old/kernel/ikernel-dual")
        (proc / "maps").write_text(f"0-1 r--p 0 00:00 1 {self.root}/guest/System/fixture\n")
        check = runpy.run_path(str(ROOT / "scripts/tuxintosh-launch"))["already_running"]
        self.assertTrue(check(self.root, self.root / "guest", proc.parent))
        self.assertFalse(check(self.root, self.root / "another", proc.parent))


if __name__ == "__main__":
    unittest.main()
