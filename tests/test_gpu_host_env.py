#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check GPU host environment setup without starting a GPU or guest."""
import io
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
launch = runpy.run_path(str(ROOT / "scripts/tuxintosh-launch"))


class GpuHostEnvironment(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.state = Path(temp.name) / "state"
        self.state.mkdir()
        self.envs = []

    def call(self, selected, portal_dir=None, source=None):
        class ImmediateThread:
            def __init__(self, target, args=(), daemon=None):
                self.target, self.args = target, args

            def start(self):
                self.target(*self.args)

        def fake_popen(cmd, **kwargs):
            env = kwargs["env"]
            self.envs.append((cmd, env))
            proc = type("Proc", (), {"pid": 123, "poll": lambda self: None})()
            proc.stdout = io.BytesIO(b"listening on " + cmd[-1].encode() + b"\n")
            return proc

        fake_subprocess = type("Subprocess", (), {
            "Popen": staticmethod(fake_popen),
            "PIPE": subprocess.PIPE,
            "STDOUT": subprocess.STDOUT,
            "DEVNULL": subprocess.DEVNULL,
        })
        globals_ = launch["begin_gpu"].__globals__
        with patch.dict(globals_, {
            "STATE": self.state,
            "HERE": self.state,
            "threading": type("Threading", (), {"Thread": ImmediateThread, "Event": threading.Event}),
            "subprocess": fake_subprocess,
            "set_process_nice": lambda *args: True,
            "OSError": OSError,
        }):
            with patch.dict(os.environ, source or {}, clear=True):
                launch["begin_gpu"]("@test-gpu", False, selected, portal_dir)
        return self.envs[-1][1]

    def test_intel_enables_panel_copy_and_portal_reuse(self):
        selected = dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD="/icd/intel_icd.json",
                        TUXINTOSH_RENDER_NODE="/dev/dri/renderD128",
                        DRI_PRIME="pci-0000_08_00_0")
        stale = dict(MESA_SHADER_CACHE_DISABLE="true", MANGOHUD="1",
                     VK_LOADER_LAYERS_DISABLE="VK_LAYER_existing",
                     VK_INSTANCE_LAYERS="VK_LAYER_MANGOHUD_overlay")
        env = self.call(selected, source=stale)
        self.assertEqual(env["TUX_PANEL_GPU"], "1")
        self.assertEqual(env["TUX_REUSE_IMPORT"], "1")
        self.assertEqual(env["VK_DRIVER_FILES"], selected["TUX_GPU_ICD"])
        self.assertEqual(env["DISABLE_LAYER_NV_OPTIMUS_1"], "1")
        self.assertIn("VK_LAYER_NV_optimus", env["VK_LOADER_LAYERS_DISABLE"])
        self.assertIn("VK_LAYER_existing", env["VK_LOADER_LAYERS_DISABLE"])
        self.assertEqual(env["MESA_SHADER_CACHE_MAX_SIZE"], "4G")
        for key in ("MESA_SHADER_CACHE_DISABLE", "MANGOHUD", "VK_INSTANCE_LAYERS",
                    "__GL_SHADER_DISK_CACHE"):
            self.assertNotIn(key, env)
        env = self.call(selected, portal_dir=self.state / "portals")
        self.assertEqual(env["VK_INSTANCE_LAYERS"], "VK_LAYER_TUXINTOSH_portal")
        self.assertEqual(env["TUXINTOSH_PORTAL_DIR"], str(self.state / "portals"))
        self.assertEqual(env["TUX_REUSE_IMPORT"], "1")

    def test_amd_does_not_receive_intel_panel_settings(self):
        selected = dict(TUX_GPU_VENDOR="amd", TUX_GPU_ICD="/icd/radeon_icd.json",
                        TUXINTOSH_RENDER_NODE="/dev/dri/renderD128")
        env = self.call(selected)
        self.assertNotIn("TUX_PANEL_GPU", env)
        self.assertNotIn("TUX_REUSE_IMPORT", env)
        self.assertEqual(env["DISABLE_LAYER_NV_OPTIMUS_1"], "1")

    def test_nvidia_keeps_panel_copy_reuse_and_shader_cache(self):
        selected = dict(TUX_GPU_VENDOR="nvidia", TUX_GPU_ICD="/icd/nvidia_icd.json",
                        TUXINTOSH_RENDER_NODE="/dev/dri/renderD128")
        env = self.call(selected, portal_dir=self.state / "portals")
        self.assertEqual(env["TUX_PANEL_GPU"], "1")
        self.assertEqual(env["TUX_REUSE_IMPORT"], "1")
        self.assertEqual(env["__GL_SHADER_DISK_CACHE"], "1")
        self.assertNotIn("DISABLE_LAYER_NV_OPTIMUS_1", env)


if __name__ == "__main__":
    unittest.main()
