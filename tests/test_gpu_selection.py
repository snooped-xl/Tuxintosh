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

    def select(self, vendor="auto", node=None, **kwargs):
        return self.api["select_gpu"](vendor, node, dev=self.dev, drm=self.drm, dirs=[self.icd], **kwargs)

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

    def test_intel_hybrid_policy_and_aliases(self):
        prefer = self.api["preferred_gpu_vendor"]
        self.assertEqual(prefer("i915", {"intel"}, ac_power=False), "intel")
        self.assertEqual(prefer("xe", {"intel"}, ac_power=False), "intel")
        for driver in ("i915", "xe"):
            self.assertEqual(prefer(driver, {"intel", "nvidia"}, ac_power=True), "nvidia")
            self.assertEqual(prefer(driver, {"intel", "nvidia"}, ac_power=False), "intel")
        self.assertEqual(prefer("amdgpu", {"amd", "nvidia"}, ac_power=True), "nvidia")
        self.assertEqual(prefer("amdgpu", {"amd", "nvidia"}, ac_power=False), "amd")

        self.add_gpu("0x8086", "0000:08:00.0", True, 128)
        self.add_gpu("0x10de", "0000:01:00.0", False, 129)
        (self.icd / "intel_icd.json").touch()
        (self.icd / "nvidia_icd.json").touch()
        on_ac = self.select(display_driver="i915", ac_power=True)
        self.assertEqual(on_ac["TUX_GPU_VENDOR"], "nvidia")
        self.assertEqual(on_ac["DRI_PRIME"], "pci-0000_01_00_0")
        on_battery = self.select(display_driver="i915", ac_power=False)
        self.assertEqual(on_battery["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(on_battery["DRI_PRIME"], "pci-0000_08_00_0")
        self.assertEqual(self.select("intel")["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(self.select("anv")["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(self.select("igpu")["TUX_GPU_VENDOR"], "intel")

    def test_display_vendor_preferred_without_nvidia(self):
        self.add_gpu("0x8086", "0000:08:00.0", True, 128)
        self.add_gpu("0x1002", "0000:0a:00.0", False, 129)
        (self.icd / "intel_icd.json").touch()
        (self.icd / "radeon_icd.json").touch()
        self.assertEqual(self.select(display_driver="i915", ac_power=True)["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(self.select("igpu", display_driver="i915")["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(self.select(display_driver="amdgpu", ac_power=True)["TUX_GPU_VENDOR"], "amd")
        self.assertEqual(self.select("igpu", display_driver="amdgpu")["TUX_GPU_VENDOR"], "amd")
        prefer = self.api["preferred_gpu_vendor"]
        self.assertEqual(prefer("i915", {"amd", "intel"}, ac_power=True), "intel")
        self.assertEqual(prefer("amdgpu", {"amd", "intel"}, ac_power=True), "amd")
        self.assertEqual(prefer(None, {"amd", "intel"}, ac_power=True), "amd")

    def test_intel_only_igpu_alias(self):
        self.add_gpu("0x8086")
        (self.icd / "intel_icd.json").touch()
        self.assertEqual(self.select("igpu")["TUX_GPU_VENDOR"], "intel")
        self.assertEqual(self.select("anv")["TUX_GPU_VENDOR"], "intel")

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
                 "MESA_VK_DEVICE_SELECT": "10de:1f02", "VK_LOADER_DRIVERS_SELECT": "nvidia_icd.json",
                 "VK_ICD_FILENAMES": "/old.json", "VK_DRIVER_FILES": "/old.json",
                 "__GL_SHADER_DISK_CACHE_SIZE": "4294967296", "LIBGL_ALWAYS_SOFTWARE": "1"}
        selected = self.select("intel")
        env = self.api["graphics_environment"](stale, selected)
        self.assertEqual(stale["DRI_PRIME"], "1")
        self.assertEqual(env["DRI_PRIME"], selected["DRI_PRIME"])
        self.assertNotIn("__GLX_VENDOR_LIBRARY_NAME", env)
        self.assertNotIn("__NV_PRIME_RENDER_OFFLOAD", env)
        self.assertNotIn("__EGL_VENDOR_LIBRARY_FILENAMES", env)
        self.assertNotIn("MESA_VK_DEVICE_SELECT", env)
        self.assertNotIn("VK_LOADER_DRIVERS_SELECT", env)
        self.assertNotIn("__GL_SHADER_DISK_CACHE_SIZE", env)
        self.assertNotIn("LIBGL_ALWAYS_SOFTWARE", env)
        self.assertEqual(env["DISABLE_LAYER_NV_OPTIMUS_1"], "1")
        self.assertIn("VK_LAYER_NV_optimus", env["VK_LOADER_LAYERS_DISABLE"])
        for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES"):
            self.assertEqual(env[key], selected["TUX_GPU_ICD"])

    def test_mesa_graphics_environment_disables_nvidia_optimus_layers(self):
        selected = dict(TUX_GPU_VENDOR="amd", TUX_GPU_ICD="/icd/radeon_icd.json")
        stale = {"VK_LOADER_LAYERS_DISABLE": "VK_LAYER_existing"}
        env = self.api["graphics_environment"](stale, selected)
        self.assertEqual(env["DISABLE_LAYER_NV_OPTIMUS_1"], "1")
        self.assertEqual(env["VK_LOADER_LAYERS_DISABLE"],
                         "VK_LAYER_existing,VK_LAYER_NV_optimus,VK_LAYER_NV_present")
        nvidia = self.api["graphics_environment"](
            stale, dict(TUX_GPU_VENDOR="nvidia", TUX_GPU_ICD="/icd/nvidia_icd.json"))
        self.assertNotIn("DISABLE_LAYER_NV_OPTIMUS_1", nvidia)
        self.assertEqual(nvidia["VK_LOADER_LAYERS_DISABLE"], "VK_LAYER_existing")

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


if __name__ == "__main__":
    unittest.main()
