# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the launcher and Linux app bridge without a GPU or desktop."""
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch


repo = Path(__file__).resolve().parents[2]
graphics_environment = runpy.run_path(str(repo / "scripts/tuxintosh-launch"))["graphics_environment"]
bridge = runpy.run_path(str(repo / "desktop/linux-apps"))
manager = bridge["Manager"]


class PortalGraphics(unittest.TestCase):
    def portal(self, source):
        with patch.dict(os.environ, source, clear=True):
            result = manager._base_env(None)
            self.assertEqual(dict(os.environ), source)
            return result

    def test_radv(self):
        inherited = dict(__GLX_VENDOR_LIBRARY_NAME="nvidia", __NV_PRIME_RENDER_OFFLOAD="1",
                         __EGL_VENDOR_LIBRARY_FILENAMES="/old/nvidia.json",
                         VK_ICD_FILENAMES="/old/nvidia.json", VK_DRIVER_FILES="/old/nvidia.json",
                         VK_INSTANCE_LAYERS="VK_LAYER_TUXINTOSH_portal", DRI_PRIME="1")
        selected = dict(TUX_GPU_VENDOR="amd", TUX_GPU_ICD="/drivers/radeon_icd.x86_64.json",
                        DRI_PRIME="pci-0000_0a_00_0", TUXINTOSH_RENDER_NODE="/dev/dri/renderD129")
        result = self.portal(graphics_environment(inherited, selected))
        self.assertEqual(result, dict(selected, VK_DRIVER_FILES=selected["TUX_GPU_ICD"],
                                      VK_ICD_FILENAMES=selected["TUX_GPU_ICD"],
                                      DISABLE_LAYER_NV_OPTIMUS_1="1",
                                      VK_LOADER_LAYERS_DISABLE="VK_LAYER_NV_optimus,VK_LAYER_NV_present"))

    def test_intel(self):
        inherited = dict(__GLX_VENDOR_LIBRARY_NAME="nvidia", __NV_PRIME_RENDER_OFFLOAD="1",
                         __EGL_VENDOR_LIBRARY_FILENAMES="/old/nvidia.json",
                         VK_ICD_FILENAMES="/old/nvidia.json", VK_DRIVER_FILES="/old/nvidia.json",
                         VK_INSTANCE_LAYERS="VK_LAYER_TUXINTOSH_portal", DRI_PRIME="1")
        selected = dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD="/drivers/intel_icd.x86_64.json",
                        DRI_PRIME="pci-0000_08_00_0", TUXINTOSH_RENDER_NODE="/dev/dri/renderD128")
        result = self.portal(graphics_environment(inherited, selected))
        self.assertEqual(result, dict(selected, VK_DRIVER_FILES=selected["TUX_GPU_ICD"],
                                      VK_ICD_FILENAMES=selected["TUX_GPU_ICD"],
                                      TUX_REUSE_IMPORT="1", MESA_SHADER_CACHE_MAX_SIZE="4G",
                                      DISABLE_LAYER_NV_OPTIMUS_1="1",
                                      VK_LOADER_LAYERS_DISABLE="VK_LAYER_NV_optimus,VK_LAYER_NV_present"))
        self.assertEqual(self.portal(dict(TUX_GPU_VENDOR="intel"))["VK_DRIVER_FILES"],
                         "/usr/share/vulkan/icd.d/intel_icd.json")
        self.assertEqual(self.portal(dict(TUX_GPU_VENDOR="intel"))["TUX_REUSE_IMPORT"], "1")

    def test_nvidia(self):
        for src, icd in [({}, "/usr/share/vulkan/icd.d/nvidia_icd.json"),
                         (dict(TUX_GPU_VENDOR="nvidia", TUX_GPU_ICD="/drivers/nv.json"), "/drivers/nv.json")]:
            with self.subTest(src=src):
                result = self.portal(src)
                self.assertEqual(result["VK_DRIVER_FILES"], icd)
                self.assertEqual(result["VK_ICD_FILENAMES"], icd)
                self.assertIn("nvidia", result["__EGL_VENDOR_LIBRARY_FILENAMES"])
                self.assertEqual(result["__GL_SHADER_DISK_CACHE"], "0")

    def test_multilib_only_expands_client_driver_list_for_same_vendor(self):
        with tempfile.TemporaryDirectory() as root:
            for vendor, prefix in (("amd", "radeon"), ("intel", "intel"), ("nvidia", "nvidia")):
                with self.subTest(vendor=vendor):
                    native = Path(root) / (prefix + "_icd.x86_64.json")
                    compat = Path(root) / (prefix + "_icd.i686.json")
                    native.touch()
                    base = self.portal(dict(TUX_GPU_VENDOR=vendor, TUX_GPU_ICD=str(native)))
                    self.assertEqual(bridge["client_graphics_env"](base), base)
                    compat.touch()
                    client = bridge["client_graphics_env"](base)
                    for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES"):
                        self.assertEqual(base[key], str(native))
                        self.assertEqual(client[key], os.pathsep.join(map(str, (native, compat))))

    def test_intel_legacy_manifest_multilib_expansion(self):
        with tempfile.TemporaryDirectory() as root:
            native = Path(root) / "intel_icd.json"
            compat = Path(root) / "intel_icd.i686.json"
            native.touch()
            base = self.portal(dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD=str(native)))
            self.assertEqual(bridge["client_graphics_env"](base), base)
            compat.touch()
            client = bridge["client_graphics_env"](base)
            for key in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES"):
                self.assertEqual(client[key], os.pathsep.join(map(str, (native, compat))))
            # An Intel fallback environment carries VK_DRIVER_FILES without TUX_GPU_ICD.
            fallback = self.portal(dict(TUX_GPU_VENDOR="intel", VK_DRIVER_FILES=str(native)))
            self.assertEqual(bridge["client_graphics_env"](fallback)["VK_DRIVER_FILES"],
                             os.pathsep.join(map(str, (native, compat))))

    def test_intel_x86_64_manifest_finds_lib32_compat(self):
        native = Path("/nonexistent/intel_icd.x86_64.json")
        compat = Path("/usr/lib32/vulkan/icd.d/intel_icd.i686.json")
        base = dict(TUX_GPU_VENDOR="intel", TUX_GPU_ICD=str(native),
                    VK_DRIVER_FILES=str(native), VK_ICD_FILENAMES=str(native))
        with patch.object(bridge["Path"], "is_file", lambda p: str(p) == str(compat)):
            client = bridge["client_graphics_env"](base)
        expected = os.pathsep.join((str(native), str(compat)))
        self.assertEqual(client["VK_DRIVER_FILES"], expected)
        self.assertEqual(client["VK_ICD_FILENAMES"], expected)

    def test_intel_fallback_clears_stale_selection_and_uses_existing_manifest(self):
        with patch.object(bridge["Path"], "is_file", lambda p: p.name == "intel_icd.json"):
            result = self.portal(dict(TUX_GPU_VENDOR="intel",
                                      MESA_VK_DEVICE_SELECT="1002:15bf",
                                      VK_LOADER_DRIVERS_SELECT="nvidia_icd.json"))
        self.assertEqual(result["VK_DRIVER_FILES"], "/usr/share/vulkan/icd.d/intel_icd.json")
        self.assertNotIn("MESA_VK_DEVICE_SELECT", result)
        self.assertNotIn("VK_LOADER_DRIVERS_SELECT", result)


if __name__ == "__main__":
    unittest.main()
