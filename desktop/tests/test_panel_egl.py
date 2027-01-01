# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify panel launch settings without a display or Mac."""
import os
from pathlib import Path
import runpy
import subprocess
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch


launch = runpy.run_path(str(Path(__file__).resolve().parents[2]/"scripts/tuxintosh-launch"))
prefer = launch["configure_panel_gl"]


class PanelEgl(unittest.TestCase):
    def test_panel_defaults_require_a_running_gpu_and_fresh_socket(self):
        run = launch["run_desktop"]
        gpu = dict(TUX_GPU_VENDOR="nvidia", TUX_GPU_ICD="/fixture.json")
        source = dict(TUX_DESKTOP="0", TUX_PANEL_TIMING_SOCKET="/stale",
                      XDG_SESSION_TYPE="wayland", WAYLAND_DISPLAY="fixture")
        for mode, rate in (("display-only", 180), ("gpu-failed", 180), ("accelerated", 72),
                           ("below-threshold", 119), ("high-refresh", 120), ("high-refresh", 180),
                           ("opt-out", 180), ("apps-only", 180)):
            running = mode not in ("display-only", "gpu-failed")
            settings = dict(source, TUX_EARLY_READBACK="0") if mode == "opt-out" else source
            args = SimpleNamespace(display_only=mode == "display-only", software=False, gpu="auto",
                                   rate=rate, unpaced=False, size="2560x1440", diagnostic=False,
                                   secondary=None, apps_only=mode == "apps-only")
            start = Mock(side_effect=RuntimeError() if mode == "gpu-failed" else None)
            with (self.subTest(mode=mode, rate=rate), patch.dict(os.environ, settings, clear=True),
                  patch.dict(run.__globals__, signal=Mock(), note=Mock(), desktop_scope=Mock(),
                             select_gpu=Mock(return_value=gpu), begin_gpu=start, stop=Mock(),
                             default_pages=Mock(return_value=True), SCRATCH=Mock()),
                  patch.object(Path, "is_file", lambda p: p.name == "reims-graphics"),
                  patch.object(runpy, "run_path", side_effect=OSError),
                  patch.object(os, "open"), patch.object(os, "close"),
                  patch.object(subprocess, "run", return_value=SimpleNamespace(returncode=0)),
                  patch.object(subprocess, "Popen", side_effect=StopIteration) as window):
                # Stop at the launch boundary before Qt or the guest can start.
                with self.assertRaises(StopIteration):
                    run(args, None, Mock(), [])
                self.assertEqual(start.called, mode != "display-only")
                command = window.call_args.args[0]
                self.assertEqual(command[0], launch["APP"])
                self.assertEqual("--kernel-arg=--early-readback" in command, mode == "high-refresh")
                self.assertEqual("--kernel-arg=--prepare-scanout" in command,
                                 mode in ("accelerated", "below-threshold", "opt-out", "apps-only"))
                env = window.call_args.kwargs["env"]
                self.assertNotIn("TUX_PANEL_TIMING_SOCKET", env)
                for key, value in (("TUX_PANEL_SHARED", "1"), ("TUX_PANEL_PAIR", "1"), ("TUX_PANEL_HOST_IMMEDIATE", "1"), ("__GL_SYNC_TO_VBLANK", "0"),
                                   ("TUX_PANEL_GPU", "1"), ("TUX_PANEL_FLUSH", "1"),
                                   ("QT_XCB_GL_INTEGRATION", "xcb_glx")):
                    enabled = running
                    self.assertEqual(env.get(key), value if enabled else None)

    def test_intel_panel_uses_gpu_import_without_nvidia_overrides(self):
        run = launch["run_desktop"]
        gpu = dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD="/fixture.json")
        source = dict(TUX_DESKTOP="0", XDG_SESSION_TYPE="wayland", WAYLAND_DISPLAY="fixture")
        args = SimpleNamespace(display_only=False, software=False, gpu="auto", rate=180,
                               unpaced=False, size="1920x1080", diagnostic=False,
                               secondary=None, apps_only=False)
        with (patch.dict(os.environ, source, clear=True),
              patch.dict(run.__globals__, signal=Mock(), note=Mock(), desktop_scope=Mock(),
                         select_gpu=Mock(return_value=gpu), begin_gpu=Mock(),
                         stop=Mock(), default_pages=Mock(return_value=True), SCRATCH=Mock()),
              patch.object(Path, "is_file", lambda p: p.name == "reims-graphics"),
              patch.object(runpy, "run_path", side_effect=OSError),
              patch.object(os, "open"), patch.object(os, "close"),
              patch.object(subprocess, "run", return_value=SimpleNamespace(returncode=0)),
              patch.object(subprocess, "Popen", side_effect=StopIteration) as window):
            with self.assertRaises(StopIteration):
                run(args, None, Mock(), [])
            env = window.call_args.kwargs["env"]
            for key in ("TUX_PANEL_SHARED", "TUX_PANEL_PAIR", "TUX_PANEL_GPU",
                        "TUX_PANEL_FLUSH", "TUX_PANEL_HOST_IMMEDIATE"):
                self.assertEqual(env.get(key), "1", key)
            self.assertEqual(env.get("vblank_mode"), "0")
            self.assertNotIn("__GL_SYNC_TO_VBLANK", env)
            self.assertNotIn("QT_XCB_GL_INTEGRATION", env)

    def test_non_paced_launches_clear_inherited_panel_transport(self):
        run = launch["run_desktop"]
        gpu = dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD="/fixture.json")
        panel = dict(TUX_PANEL_SHARED="1", TUX_PANEL_PAIR="1", TUX_PANEL_GPU="1",
                     TUX_PANEL_FLUSH="1", TUX_PANEL_HOST_IMMEDIATE="1")
        for label, extra, unpaced in (
                ("x11", dict(XDG_SESSION_TYPE="x11"), False),
                ("no-wayland", dict(XDG_SESSION_TYPE="wayland"), False),
                ("unpaced", dict(XDG_SESSION_TYPE="wayland", WAYLAND_DISPLAY="fixture"), True)):
            source = dict(TUX_DESKTOP="0", **panel, **extra)
            if label == "no-wayland":
                source["WAYLAND_DISPLAY"] = ""
            args = SimpleNamespace(display_only=False, software=False, gpu="auto", rate=180,
                                   unpaced=unpaced, size="1920x1080", diagnostic=False,
                                   secondary=None, apps_only=False)
            with (self.subTest(label=label), patch.dict(os.environ, source, clear=True),
                  patch.dict(run.__globals__, signal=Mock(), note=Mock(), desktop_scope=Mock(),
                             select_gpu=Mock(return_value=gpu), begin_gpu=Mock(),
                             stop=Mock(), default_pages=Mock(return_value=True), SCRATCH=Mock()),
                  patch.object(Path, "is_file", lambda p: p.name == "reims-graphics"),
                  patch.object(runpy, "run_path", side_effect=OSError),
                  patch.object(os, "open"), patch.object(os, "close"),
                  patch.object(subprocess, "run", return_value=SimpleNamespace(returncode=0)),
                  patch.object(subprocess, "Popen", side_effect=StopIteration) as window):
                with self.assertRaises(StopIteration):
                    run(args, None, Mock(), [])
                env = window.call_args.kwargs["env"]
                for key in panel:
                    self.assertNotIn(key, env, key)

    def test_application_and_login_default_to_glx_even_if_egl_probe_would_pass(self):
        for platform in ("xcb", "xcb;wayland"):
            for value in (None, "0"):
                env = {"TUX_PANEL_HOST_IMMEDIATE": "1", "QT_QPA_PLATFORM": platform}
                if value is not None:
                    env["TUX_PANEL_EGL"] = value
                with self.subTest(platform=platform, value=value), patch.object(subprocess, "run") as run:
                    run.return_value.returncode = 0
                    prefer(env)
                    run.assert_not_called()
                    self.assertEqual(env["QT_XCB_GL_INTEGRATION"], "xcb_glx")

    def test_select_only_for_the_panel_on_success(self):
        env = {"TUX_PANEL_HOST_IMMEDIATE": "1", "QT_QPA_PLATFORM": "xcb;wayland",
               "TUX_PANEL_EGL": "1"}
        with patch.object(subprocess, "run") as run:
            run.return_value.returncode = 0
            prefer(env)
            run.assert_called_once()
            self.assertEqual(run.call_args.args[0], [launch["APP"], "--check-nvidia-egl"])
            self.assertEqual(run.call_args.kwargs["timeout"], 2)
            candidate = run.call_args.kwargs["env"]
            self.assertIsNot(candidate, env)
            self.assertEqual(candidate, env)
            self.assertEqual(env["QT_XCB_GL_INTEGRATION"], "xcb_egl")

    def test_preserve_overrides(self):
        for option in ({"QT_XCB_GL_INTEGRATION": "xcb_glx"}, {"QT_XCB_GL_INTEGRATION": ""},
                       {"TUX_PANEL_HOST_IMMEDIATE": "0"}, {"QT_XCB_GL_INTEGRATION": "xcb_egl"}):
            env = {"TUX_PANEL_HOST_IMMEDIATE": "1", **option}
            before = env.copy()
            with patch.object(subprocess, "run") as run:
                prefer(env)
                run.assert_not_called()
                self.assertEqual(before, env)

    def test_failed_probe_keeps_default_driver(self):
        for failure in (1, -6, OSError(), subprocess.TimeoutExpired("probe", 2)):
            env = {"TUX_PANEL_HOST_IMMEDIATE": "1", "TUX_PANEL_EGL": "1"}
            with patch.object(subprocess, "run") as run:
                if isinstance(failure, int):
                    run.return_value.returncode = failure
                else:
                    run.side_effect = failure
                prefer(env)
                self.assertNotIn("QT_XCB_GL_INTEGRATION", env)


if __name__ == "__main__":
    unittest.main()
