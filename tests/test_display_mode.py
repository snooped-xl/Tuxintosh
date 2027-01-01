#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic checks for native display mode detection and CLI overrides."""
import argparse
import importlib.machinery
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("tuxintosh_launch", str(ROOT / "scripts" / "tuxintosh-launch"))
spec = importlib.util.spec_from_loader("tuxintosh_launch", loader)
launcher = importlib.util.module_from_spec(spec)
loader.exec_module(launcher)

LAPTOP_XRANDR = """Screen 0: minimum 16 x 16, current 1920 x 1200, maximum 32767 x 32767
eDP-1 connected primary 1920x1200+0+0 (normal left inverted right x axis y axis) 344mm x 215mm
   1920x1200    164.87*+
   1920x1080    164.83
"""

MULTI_XRANDR = """Screen 0: minimum 16 x 16, current 4480 x 1440, maximum 32767 x 32767
eDP-1 connected 1920x1200+0+0 344mm x 215mm
   1920x1200    164.87*+
DP-1 connected primary 2560x1440+1920+0 597mm x 336mm
   2560x1440    144.00*+  60.00
HDMI-1 disconnected
"""

UHD_HIGH_HZ = """Screen 0: minimum 16 x 16, current 3840 x 2160, maximum 32767 x 32767
DP-1 connected primary 3840x2160+0+0
   3840x2160    144.00*+
"""


class TestDisplayMode(unittest.TestCase):
    def test_laptop_16_10_high_hz_detection(self):
        self.assertEqual(launcher.parse_xrandr_mode(LAPTOP_XRANDR, "eDP-1"), ("1920x1200", 165))
        self.assertEqual(launcher.parse_xrandr_mode(LAPTOP_XRANDR, None), ("1920x1200", 165))

    def test_multi_monitor_selects_requested_output(self):
        self.assertEqual(launcher.parse_xrandr_mode(MULTI_XRANDR, "eDP-1"), ("1920x1200", 165))
        self.assertEqual(launcher.parse_xrandr_mode(MULTI_XRANDR, "DP-1"), ("2560x1440", 144))
        self.assertEqual(launcher.parse_xrandr_mode(MULTI_XRANDR, None), ("2560x1440", 144))
        self.assertEqual(launcher.parse_xrandr_mode(MULTI_XRANDR, "HDMI-1"), (None, None))

    def test_fastest_rate_at_native_size_only(self):
        modes = """DP-1 connected primary 1280x720+0+0
   1920x1080   60.00 +  72.00
   1280x720    120.00* 144.00
"""
        self.assertEqual(launcher.parse_xrandr_mode(modes, None), ("1920x1080", 72))
        self.assertEqual(launcher.parse_xrandr_mode(modes.replace(" +", ""), None), ("1280x720", 144))
        self.assertEqual(launcher.parse_xrandr_mode(modes.replace(" +", "*+"), None), ("1920x1080", 72))

    def test_displayid_high_bandwidth_modes(self):
        size, hz = launcher.parse_xrandr_mode(UHD_HIGH_HZ, "DP-1")
        self.assertEqual(size, "3840x2160")
        self.assertEqual(hz, 144)
        self.assertEqual(launcher.panel_rate(360), 300)

    def test_fallback_when_xrandr_missing_and_cli_overrides(self):
        with patch.object(launcher.subprocess, "check_output", side_effect=FileNotFoundError):
            self.assertEqual(launcher.resolve_display_mode(None, None, "eDP-1"), ("1920x1080", 72))
            self.assertEqual(launcher.resolve_display_mode("1920x1200", 120, "eDP-1"), ("1920x1200", 120))

        with patch.object(launcher.subprocess, "check_output", return_value=LAPTOP_XRANDR):
            self.assertEqual(launcher.resolve_display_mode(None, None, "eDP-1"), ("1920x1200", 165))
            self.assertEqual(launcher.resolve_display_mode("1920x1080", None, "eDP-1"), ("1920x1080", 165))
            self.assertEqual(launcher.resolve_display_mode(None, 60, "eDP-1"), ("1920x1200", 60))

    def test_explicit_refresh_still_fits_the_virtual_clock(self):
        with patch.object(launcher, "detect_display_mode", side_effect=AssertionError):
            self.assertEqual(launcher.resolve_display_mode("3840x2160", 144, None), ("3840x2160", 144))
            self.assertEqual(launcher.resolve_display_mode("2560x1440", 180, None), ("2560x1440", 180))
            self.assertEqual(launcher.resolve_display_mode("1920x1080", 72, None), ("1920x1080", 72))

    def test_parse_panel_size_validation(self):
        self.assertEqual(launcher.parse_panel_size("1920x1200"), "1920x1200")
        self.assertEqual(launcher.parse_panel_size("2560x1440"), "2560x1440")
        for bad in ("", "1920", "100x100", "5000x2000", "1920x1080x60"):
            with self.assertRaises(argparse.ArgumentTypeError):
                launcher.parse_panel_size(bad)

    def test_xwayland_fractional_scaling_prefers_drm_native_size(self):
        scaled = """Screen 0: minimum 16 x 16, current 1536 x 864, maximum 32767 x 32767
XWAYLAND0 connected primary 1536x864+0+0
   1536x864      60.00*+
"""
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            drm = Path(tmp)
            panel = drm / "card1-eDP-1"
            panel.mkdir()
            (panel / "status").write_text("connected\n")
            (panel / "enabled").write_text("enabled\n")
            (panel / "modes").write_text("1920x1080\n1280x720\n")
            with patch.object(launcher.subprocess, "check_output", return_value=scaled):
                self.assertEqual(launcher.detect_display_mode(None, drm=drm), ("1920x1080", 60))

    def test_wallpaper_aerials_excluded_from_metal(self):
        self.assertIn("WallpaperAgent", launcher.GPU_EXCLUDE)
        self.assertIn("WallpaperAerialsExtension", launcher.GPU_EXCLUDE)
        self.assertNotIn("Discord Helper (GPU)", launcher.GPU_EXCLUDE)
        with patch.dict("os.environ", {"TUX_GPU_EXCLUDE": "Helper One, Helper Two"}):
            exclusions = launcher.gpu_excludes()
        self.assertIn("Helper One", exclusions)
        self.assertIn("Helper Two", exclusions)

    def test_vulkan_icd_selection(self):
        self.assertEqual(launcher.select_vulkan_icd("amd")[0], launcher.AMD_ICD)
        self.assertEqual(launcher.select_vulkan_icd("igpu")[0], launcher.AMD_ICD)
        self.assertEqual(launcher.select_vulkan_icd("nvidia")[0], launcher.NVIDIA_ICD)
        self.assertEqual(launcher.select_vulkan_icd("dgpu")[0], launcher.NVIDIA_ICD)
        with patch.object(launcher.Path, "is_file", return_value=True):
            # Hybrid AMD+NVIDIA laptop: AC power uses RTX dGPU, battery uses
            # AMD iGPU so the dGPU stays suspended in D3cold.
            self.assertEqual(launcher.select_vulkan_icd("auto", drm_drv="amdgpu", ac_power=True)[0], launcher.NVIDIA_ICD)
            self.assertEqual(launcher.select_vulkan_icd("auto", drm_drv="amdgpu", ac_power=False)[0], launcher.AMD_ICD)
            self.assertEqual(launcher.select_vulkan_icd("auto", drm_drv="nvidia", ac_power=False)[0], launcher.NVIDIA_ICD)
        self.assertEqual(launcher.preferred_gpu_vendor("amdgpu", {"amd", "nvidia"}, ac_power=True), "nvidia")
        self.assertEqual(launcher.preferred_gpu_vendor("amdgpu", {"amd", "nvidia"}, ac_power=False), "amd")
        self.assertEqual(launcher.preferred_gpu_vendor("nvidia", {"amd", "nvidia"}, ac_power=False), "nvidia")

    def test_nvidia_powermizer_handles_missing_or_failing_binary(self):
        with patch.object(launcher.Path, "is_file", return_value=False):
            self.assertFalse(launcher.set_nvidia_powermizer(1))
        with patch.object(launcher.Path, "is_file", return_value=True):
            with patch.object(launcher.subprocess, "run", side_effect=OSError("no display")):
                self.assertFalse(launcher.set_nvidia_powermizer(1))
            ok = type("R", (), {"returncode": 0})()
            with patch.object(launcher.subprocess, "run", return_value=ok) as run_mock:
                self.assertTrue(launcher.set_nvidia_powermizer(1))
                self.assertTrue(launcher.set_nvidia_powermizer(0))
                self.assertEqual(run_mock.call_count, 2)

    def test_nvidia_core_clocks_non_interactive(self):
        with patch.object(launcher.Path, "is_file", return_value=False):
            self.assertFalse(launcher.set_nvidia_core_clocks("2200,3090"))
        with patch.object(launcher.Path, "is_file", return_value=True):
            fail = type("R", (), {"returncode": 1})()
            with patch.object(launcher.subprocess, "run", return_value=fail):
                self.assertFalse(launcher.set_nvidia_core_clocks("2200,3090"))
            ok = type("R", (), {"returncode": 0})()
            with patch.object(launcher.subprocess, "run", return_value=ok) as run_mock:
                self.assertTrue(launcher.set_nvidia_core_clocks("2200,3090"))
                self.assertTrue(launcher.set_nvidia_core_clocks(None))
                self.assertIn("-lgc", run_mock.call_args_list[0].args[0])
                self.assertIn("-rgc", run_mock.call_args_list[1].args[0])

    def test_priority_clamp_never_lowers_priority_without_permission(self):
        with patch.object(launcher.resource, "getrlimit", return_value=(0, 0)):
            self.assertEqual(launcher._clamp_nice(-9), 0)
        with patch.object(launcher.resource, "getrlimit", return_value=(20, 20)):
            self.assertEqual(launcher._clamp_nice(-9), 0)
        with patch.object(launcher.resource, "getrlimit", return_value=(40, 40)):
            self.assertEqual(launcher._clamp_nice(-9), -9)

    def test_surface_ram_scales_with_vram(self):
        self.assertEqual(launcher.surface_ram_mb(None), 1024)
        self.assertEqual(launcher.surface_ram_mb(2048), 1024)
        self.assertEqual(launcher.surface_ram_mb(8151), 2816)
        self.assertEqual(launcher.surface_ram_mb(16384), 4096)
        with patch.dict("os.environ", TUX_SURFACE_RAM_MB="3072"):
            self.assertEqual(launcher.surface_ram_mb(8151), 3072)


    def test_is_unified_memory_gpu_distinguishes_apu_from_dgpu(self):
        with tempfile.TemporaryDirectory() as tmp:
            drm = Path(tmp)
            apu = drm / "renderD128/device"
            apu.mkdir(parents=True)
            (apu / "mem_info_vram_total").write_text(str(512 << 20) + "\n")
            (apu / "mem_info_gtt_total").write_text(str(7612 << 20) + "\n")
            dgpu = drm / "renderD129/device"
            dgpu.mkdir(parents=True)
            (dgpu / "mem_info_vram_total").write_text(str(16384 << 20) + "\n")
            (dgpu / "mem_info_gtt_total").write_text(str(16384 << 20) + "\n")
            self.assertTrue(launcher.is_unified_memory_gpu(
                {"TUX_GPU_VENDOR": "amd", "TUXINTOSH_RENDER_NODE": "/dev/dri/renderD128"}, drm=drm))
            self.assertFalse(launcher.is_unified_memory_gpu(
                {"TUX_GPU_VENDOR": "amd", "TUXINTOSH_RENDER_NODE": "/dev/dri/renderD129"}, drm=drm))
            self.assertTrue(launcher.is_unified_memory_gpu({"TUX_GPU_VENDOR": "intel"}, drm=drm))
            self.assertFalse(launcher.is_unified_memory_gpu({"TUX_GPU_VENDOR": "nvidia"}, drm=drm))


if __name__ == "__main__":
    unittest.main()
