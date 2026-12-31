#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""AMD, Intel and NVIDIA driver and render node selection without real GPU access."""
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


class Graphics(unittest.TestCase):
    def setUp(self):
        self.api = runpy.run_path(str(ROOT / "scripts/tuxintosh-launch"))
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.dev = self.base / "dev/dri"
        self.drm = self.base / "drm"
        self.icd = self.base / "icd.d"
        self.dev.mkdir(parents=True)
        self.icd.mkdir()

    def add_gpu(self, vendor="0x1002", address="0000:0a:00.0", primary=True, index=128):
        device = self.base / address
        device.mkdir()
        (device / "vendor").write_text(vendor)
        (device / "boot_vga").write_text(str(int(primary)))
        node = "renderD" + str(index)
        (self.drm / node).mkdir(parents=True)
        (self.drm / node / "device").symlink_to(device)
        (self.dev / node).touch()
        return str(self.dev / node)

    def select(self, vendor="auto", node=None):
        return self.api["select_gpu"](vendor, node, dev=self.dev, drm=self.drm, dirs=[self.icd])

    def test_mesa_manifest_variants_and_pci(self):
        node = self.add_gpu()
        for name in ("radeon_icd.json", "radeon_icd.x86_64.json"):
            (self.icd / name).touch()
            self.assertEqual(self.select(), dict(TUX_GPU_VENDOR="amd", TUX_GPU_ICD=str(self.icd / name),
                                                 DRI_PRIME="pci-0000_0a_00_0", TUXINTOSH_RENDER_NODE=node))

    def test_multi_gpu_selection(self):
        (self.icd / "nvidia_icd.json").touch()
        (self.icd / "radeon_icd.json").touch()
        node = self.add_gpu()
        other = self.add_gpu("0x10de", "0000:02:00.0", False, 129)
        self.assertEqual(self.select()["TUX_GPU_VENDOR"], "amd")
        self.assertEqual(self.select("nvidia")["TUXINTOSH_RENDER_NODE"], other)
        self.assertEqual(self.select(node=other)["TUX_GPU_VENDOR"], "nvidia")
        with self.assertRaises(RuntimeError):
            self.select("amd", other)
        alias = self.base / "by-path"
        alias.symlink_to(node)
        self.assertEqual(self.select(node=alias)["TUXINTOSH_RENDER_NODE"], node)
        Path(node).unlink()
        self.assertEqual(self.select()["TUX_GPU_VENDOR"], "nvidia")
        with self.assertRaises(RuntimeError):
            self.select(node=node)

    def test_ignores_wrong_arch_and_unavailable_hardware(self):
        self.add_gpu()
        for name in ("radeon_icd.i686.json", "nvidia_icd.json", "lvp_icd.json"):
            (self.icd / name).touch()
        with self.assertRaises(RuntimeError):
            self.select()
        (self.dev.parent / "nvidiactl").touch()
        fallback = self.select()
        self.assertEqual(fallback["TUX_GPU_VENDOR"], "nvidia")
        with patch.dict(self.api["portal_available"].__globals__, note=lambda msg: None):
            self.assertFalse(self.api["portal_available"](fallback))
        self.assertTrue(self.api["portal_available"]({"TUXINTOSH_RENDER_NODE": "/dev/dri/renderD129"}))
        with self.assertRaises(RuntimeError):
            self.select("amd")

    def test_same_priority_preserves_nvidia_unless_amd_requested(self):
        self.add_gpu()
        self.add_gpu("0x10de", "0000:02:00.0", True, 129)
        (self.icd / "nvidia_icd.json").touch()
        (self.icd / "radeon_icd.json").touch()
        self.assertEqual(self.select()["TUX_GPU_VENDOR"], "nvidia")
        self.assertEqual(self.select("amd")["TUX_GPU_VENDOR"], "amd")

    def test_radv_overrides_stale_offload_selection_without_changing_parent(self):
        self.add_gpu()
        (self.icd / "radeon_icd.json").touch()
        stale = {"DRI_PRIME": "1", "__GLX_VENDOR_LIBRARY_NAME": "nvidia",
                 "MESA_VK_DEVICE_SELECT": "10de:1f02", "VK_ICD_FILENAMES": "/old.json",
                 "VK_DRIVER_FILES": "/old.json"}
        selected = self.select("amd")
        env = self.api["graphics_environment"](stale, selected)
        self.assertEqual(stale["DRI_PRIME"], "1")
        self.assertEqual(env["DRI_PRIME"], selected["DRI_PRIME"])
        self.assertNotIn("__GLX_VENDOR_LIBRARY_NAME", env)
        self.assertNotIn("MESA_VK_DEVICE_SELECT", env)
        for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES"):
            self.assertEqual(env[key], selected["TUX_GPU_ICD"])

    def test_intel_manifest_variants_and_pci(self):
        node = self.add_gpu("0x8086", "0000:08:00.0")
        for name in ("intel_icd.json", "intel_icd.x86_64.json"):
            (self.icd / name).touch()
            self.assertEqual(self.select("intel"), dict(TUX_GPU_VENDOR="intel",
                                 TUX_GPU_ICD=str(self.icd / name),
                                 DRI_PRIME="pci-0000_08_00_0", TUXINTOSH_RENDER_NODE=node))
            self.assertEqual(self.select()["TUX_GPU_VENDOR"], "intel")

    def test_intel_ignores_legacy_and_lavapipe_manifests(self):
        self.add_gpu("0x8086")
        for name in ("intel_icd.i686.json", "intel_hasvk_icd.json", "lvp_icd.json"):
            (self.icd / name).touch()
        with self.assertRaises(RuntimeError):
            self.select()
        (self.icd / "intel_icd.json").touch()
        self.assertEqual(self.select("intel")["TUX_GPU_VENDOR"], "intel")

    def test_intel_overrides_stale_offload_selection_without_changing_parent(self):
        self.add_gpu("0x8086")
        (self.icd / "intel_icd.json").touch()
        stale = {"DRI_PRIME": "1", "__GLX_VENDOR_LIBRARY_NAME": "nvidia",
                 "__NV_PRIME_RENDER_OFFLOAD": "1", "__EGL_VENDOR_LIBRARY_FILENAMES": "/old/nvidia.json",
                 "MESA_VK_DEVICE_SELECT": "10de:1f02", "VK_ICD_FILENAMES": "/old.json",
                 "VK_DRIVER_FILES": "/old.json"}
        selected = self.select("intel")
        env = self.api["graphics_environment"](stale, selected)
        self.assertEqual(stale["DRI_PRIME"], "1")
        self.assertEqual(env["DRI_PRIME"], selected["DRI_PRIME"])
        self.assertNotIn("__GLX_VENDOR_LIBRARY_NAME", env)
        self.assertNotIn("__NV_PRIME_RENDER_OFFLOAD", env)
        self.assertNotIn("__EGL_VENDOR_LIBRARY_FILENAMES", env)
        self.assertNotIn("MESA_VK_DEVICE_SELECT", env)
        for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES"):
            self.assertEqual(env[key], selected["TUX_GPU_ICD"])

    def test_heap_policy(self):
        guest = self.api["mac_heap_defaults"]
        with patch.dict(os.environ, {}, clear=True):
            self.assertFalse(guest({"TUX_GPU_VENDOR": "amd"}))
            self.assertFalse(guest({"TUX_GPU_VENDOR": "intel"}))
            self.assertTrue(guest({"TUX_GPU_VENDOR": "nvidia"}))
            os.environ["TUX_DEFAULT_HEAP"] = "1"
            self.assertFalse(guest({"TUX_GPU_VENDOR": "nvidia"}))
            os.environ["TUX_DEFAULT_HEAP"] = "0"
            self.assertTrue(guest({"TUX_GPU_VENDOR": "amd"}))
            self.assertTrue(guest({"TUX_GPU_VENDOR": "intel"}))


    def test_intel_anv_and_hasvk_selection_and_env(self):
        node = self.add_gpu("0x8086", "0000:00:02.0", True, 128)
        for name in ("intel_hasvk_icd.x86_64.json", "intel_icd.json", "intel_icd.x86_64.json"):
            (self.icd / name).touch()
            selected = self.select("intel")
            self.assertEqual(selected["TUX_GPU_VENDOR"], "intel")
            self.assertEqual(selected["TUXINTOSH_RENDER_NODE"], node)
            self.assertEqual(selected["DRI_PRIME"], "pci-0000_00_02_0")
        env = self.api["graphics_environment"]({"__GLX_VENDOR_LIBRARY_NAME": "nvidia"}, selected)
        self.assertNotIn("__GLX_VENDOR_LIBRARY_NAME", env)
        self.assertEqual(env["VK_ICD_FILENAMES"], selected["TUX_GPU_ICD"])
        with patch.dict(os.environ, {}, clear=True):
            self.assertFalse(self.api["mac_heap_defaults"](selected))


if __name__ == "__main__":
    unittest.main()
