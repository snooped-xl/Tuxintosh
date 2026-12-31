# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline launcher scope tests. No service manager or graphical session."""
from pathlib import Path
import os
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


launcher = Path(__file__).resolve().parents[2] / "scripts/tuxintosh-launch"


class BridgeFeedback(unittest.TestCase):
    def test_explicit_mode_and_private_address(self):
        setup = runpy.run_path(str(launcher))["bridge_feedback"]
        for mode, dual, expected in (("", "0", None), ("unknown", "0", None),
                                     ("observe", "0", "observe"), ("adaptive", "0", "adaptive"),
                                     ("adaptive", "1", "observe")):
            with self.subTest(mode=mode, dual=dual):
                panel = dict(TUX_DUAL_DISPLAY=dual, TUX_PANEL_TIMING_SOCKET="/stale",
                             TUX_PROTECT=mode, TUX_PANEL_TIMING_LOG="panel", TUX_PROTECT_LOG="manager")
                manager = setup(panel, dict(panel), Path("/private-boot"))
                self.assertEqual(manager.get("TUX_PROTECT"), expected)
                self.assertNotIn("TUX_PROTECT_LOG", panel)
                self.assertNotIn("TUX_PANEL_TIMING_LOG", manager)
                for env in panel, manager:
                    self.assertEqual(env.get("TUX_PANEL_TIMING_SOCKET"),
                                     "/private-boot/pace.sock" if expected else None)


class DesktopScope(unittest.TestCase):
    def setUp(self):
        self.scope = runpy.run_path(str(launcher))["desktop_scope"]
        self.unit = "tuxintosh-desktop-321-abcdefghij.scope"
        self.files = {
            "/sys/fs/cgroup/cgroup.controllers": "memory cpu io",
            "/proc/meminfo": "MemTotal: 33554432 kB\n",
            "/proc/self/cgroup": "0::/user.slice/" + self.unit + "\n",
        }
        self.enterContext(mock.patch.dict(os.environ, TUX_DESKTOP_SCOPE="1"))
        self.enterContext(mock.patch.object(os, "getuid", return_value=1234))
        self.enterContext(mock.patch.object(os, "getpid", return_value=321))
        self.enterContext(mock.patch("secrets.token_hex", return_value="abcdefghij"))
        self.bus = self.enterContext(mock.patch.object(Path, "is_socket", return_value=True))
        self.enterContext(mock.patch.object(Path, "is_file", return_value=True))
        self.enterContext(mock.patch.object(Path, "read_text", lambda p: self.files[str(p)]))
        self.run = self.enterContext(mock.patch.object(subprocess, "run"))
        self.run.return_value.returncode = 0

    def test_controls(self):
        self.assertTrue(self.scope())
        cmd = self.run.call_args.args[0]
        self.assertEqual(cmd[1], "--address=unix:path=/run/user/1234/bus")
        self.assertEqual(cmd[cmd.index("StartTransientUnit"):], [
            "StartTransientUnit", "ssa(sv)a(sa(sv))", self.unit, "fail", "4",
            "PIDs", "au", "1", "321", "CollectMode", "s", "inactive-or-failed",
            "CPUWeight", "t", "150", "MemoryLow", "t", str(1536 << 20), "0"])
        self.assertLessEqual(self.run.call_args.kwargs["timeout"], 1)
        self.assertEqual(self.run.call_args.kwargs["env"], {"PATH": "/usr/bin:/bin"})

    def test_partial_controllers(self):
        self.files["/proc/meminfo"] = "MemTotal: 8388608 kB\n"
        for controller, expected in [
                ("cpu", ["CPUWeight", "t", "150"]),
                ("memory", ["MemoryLow", "t", str((8 << 30) // 10)])]:
            self.files["/sys/fs/cgroup/cgroup.controllers"] = controller
            self.assertTrue(self.scope())
            self.assertEqual(self.run.call_args.args[0][-4:-1], expected)

    def test_skip(self):
        os.environ["TUX_DESKTOP_SCOPE"] = "0"
        self.assertFalse(self.scope())
        os.environ["TUX_DESKTOP_SCOPE"] = "1"
        self.bus.return_value = False
        self.assertFalse(self.scope())
        self.bus.return_value = True
        self.files["/sys/fs/cgroup/cgroup.controllers"] = "io"
        self.assertFalse(self.scope())
        self.run.assert_not_called()

    def test_failure(self):
        self.run.return_value.returncode = 1
        self.assertFalse(self.scope())
        self.run.return_value.returncode = 0
        self.files["/proc/self/cgroup"] = "0::/other.scope"
        with mock.patch("time.monotonic", side_effect=[0, 0.1, 0.26]):
            self.assertFalse(self.scope())
        for failure in (PermissionError(), subprocess.TimeoutExpired("busctl", 0.9)):
            self.run.side_effect = failure
            self.assertFalse(self.scope())


class Supervisor(unittest.TestCase):
    def test_supervised_worker(self):
        # Stop at the point where the real worker would request its scope.
        code = """
import os, runpy, subprocess, sys, types
worker = runpy.run_path(sys.argv[1])["supervise"]
parent = os.getpid()
def check():
    os._exit(77 if os.getpid() != parent and os.getsid(0) == os.getpid() else 78)
def reject(*args, **kwargs):
    raise AssertionError("unexpected external launch")
subprocess.Popen = reject
worker.__globals__["desktop_scope"] = check
# Reach the accelerated launch branch even on a machine with no GPU or guest.
api = worker.__globals__
api["select_gpu"] = lambda mode, node: dict(TUX_GPU_VENDOR="amd", TUX_GPU_ICD="/fixture.json")
bundle = api["DEFAULT_ROOT"] / "System/Library/Extensions" / api["BUNDLE"] / "Contents/MacOS"
bundle.mkdir(parents=True)
(bundle / "reims-graphics").touch()
args = types.SimpleNamespace(display_only=False, software=False, gpu="auto", primary=None, secondary=None,
                             size="1920x1080", rate=72, diagnostic=False)
assert worker(args, None, open("lock","a")) == 77
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, "-IB", "-c", code, str(launcher)],
                           env={"HOME": tmp, "PATH": "/usr/bin:/bin"}, cwd=tmp,
                           check=True, timeout=3)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        launcher = Path(sys.argv.pop(1)).resolve()
    unittest.main()
