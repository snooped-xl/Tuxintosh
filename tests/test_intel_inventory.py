#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check Intel GPU inventory without querying live hardware."""
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
video_device = runpy.run_path(str(ROOT / 'scripts/pc-inventory.py'))['video_device']
NAME = 'Intel(R) Arc(tm) A750 Graphics (DG2)'
SUMMARY = f"""Devices:
========
GPU0:
    vendorID           = 0x8086
    deviceID           = 0x56a1
    deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
    deviceName         = {NAME}
"""


class IntelGPUInventory(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.drm = Path(temp.name)
        self.env = dict(TUX_GPU_VENDOR='intel', TUX_GPU_ICD='/usr/share/vulkan/icd.d/intel_icd.json')
        self.add_card('renderD128')
        probe = patch('subprocess.check_output', return_value=SUMMARY)
        self.probe = probe.start()
        self.addCleanup(probe.stop)

    def add_card(self, render, vendor='0x8086', capacity=True):
        device = self.drm / render / 'device'
        device.mkdir(parents=True)
        (device / 'vendor').write_text(vendor)
        (device / 'device').write_text('0x56a1')
        if capacity:
            # i915 exposes local memory as the PCI BAR2 resource, not as
            # amdgpu's mem_info_vram_total attribute.
            (device / 'resource').write_text(
                '0x00000000fb000000 0x00000000fbffffff 0x0000000000140204\n'
                '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
                '0x0000007c00000000 0x0000007dffffffff 0x000000000014220c\n')

    def test_exact_vulkan_name_and_bar_capacity(self):
        self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))
        self.assertEqual(self.probe.call_args.kwargs['env']['VK_DRIVER_FILES'], self.env['TUX_GPU_ICD'])
        self.assertNotIn('VK_DRIVER_FILES', self.env)

    def test_sysfs_total_attribute(self):
        capacity = self.drm / 'renderD128/device/mem_info_vram_total'
        capacity.write_text(str(8192 << 20))
        self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))

    def test_intel_local_memory_attributes_and_invalid_fallthrough(self):
        device = self.drm / 'renderD128/device'
        for name in ('lmem_total_bytes', 'vram_total_bytes'):
            path = device / name
            path.write_text(str(8192 << 20))
            self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))
            path.write_text('0\n')
            # An invalid total falls through to the next valid source.
            self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))
            path.unlink()

    def test_intel_ignores_mmio_bar_when_bar2_is_invalid(self):
        capacity = self.drm / 'renderD128/device/resource'
        capacity.write_text(
            '0x00000000fb000000 0x00000000fbffffff 0x0000000000140204\n'
            '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
            '0x0000000000000000 0x0000000000000000 0x0000000000000000\n')
        self.assertIsNone(video_device(self.env, self.drm))

    def test_intel_resource2_fallback(self):
        device = self.drm / 'renderD128/device'
        (device / 'resource').unlink()
        with open(device / 'resource2', 'wb') as f:
            f.truncate(8192 << 20)
        self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))

    def test_intel_rejects_small_bar2_aperture(self):
        device = self.drm / 'renderD128/device'
        device.joinpath('resource').write_text(
            '0x00000000fb000000 0x00000000fbffffff 0x0000000000140204\n'
            '0x0000000000000000 0x0000000000000000 0x0000000000000000\n'
            '0x0000000000000000 0x000000000fffffff 0x000000000014220c\n')
        self.assertIsNone(video_device(self.env, self.drm))
        device.joinpath('resource').unlink()
        with open(device / 'resource2', 'wb') as f:
            f.truncate(256 << 20)
        self.assertIsNone(video_device(self.env, self.drm))

    def test_inventory_probe_clears_inherited_selection_overrides(self):
        env = dict(self.env, DRI_PRIME='pci-0000_02_00_0',
                   MESA_VK_DEVICE_SELECT='1002:73ff', VK_LOADER_DEVICE_SELECT='1002:73ff',
                   VK_LOADER_DRIVERS_SELECT='nvidia_icd.json', LIBGL_ALWAYS_SOFTWARE='1')
        self.assertEqual(video_device(env, self.drm), (NAME, 8192))
        probe = self.probe.call_args.kwargs['env']
        self.assertEqual(probe['VK_DRIVER_FILES'], env['TUX_GPU_ICD'])
        for key in ('DRI_PRIME', 'MESA_VK_DEVICE_SELECT', 'VK_LOADER_DEVICE_SELECT',
                    'VK_LOADER_DRIVERS_SELECT', 'LIBGL_ALWAYS_SOFTWARE'):
            self.assertNotIn(key, probe)

    def test_multiple_cards_require_unambiguous_pair(self):
        self.add_card('renderD129')
        self.assertIsNone(video_device(self.env, self.drm))
        self.env['TUXINTOSH_RENDER_NODE'] = '/dev/dri/renderD128'
        self.assertEqual(video_device(self.env, self.drm), (NAME, 8192))
        self.probe.return_value = SUMMARY + SUMMARY.replace('GPU0:', 'GPU1:')
        self.assertIsNone(video_device(self.env, self.drm))

    def test_skip_integrated_mismatched_and_invalid_devices(self):
        for before, after in [('DISCRETE', 'INTEGRATED'), ('0x8086', '0x10de'),
                              ('0x56a1', '0x1234'), (NAME, 'A' * 256), (NAME, 'A\tB')]:
            self.probe.return_value = SUMMARY.replace(before, after)
            self.assertIsNone(video_device(self.env, self.drm))

    def test_unavailable_inventory_leaves_kernel_default(self):
        for failure in (FileNotFoundError(), subprocess.TimeoutExpired('vulkaninfo', 2)):
            self.probe.side_effect = failure
            self.assertIsNone(video_device(self.env, self.drm))
        self.probe.reset_mock(side_effect=True)
        capacity = self.drm / 'renderD128/device/resource'
        for content in ("0x0 0x0 0x0\n",
                        "0x1000 0xfff 0x0\n",
                        "0x0 0x7fffffffffff 0x0\n",
                        "invalid\n"):
            capacity.write_text(content)
            self.assertIsNone(video_device(self.env, self.drm))
        capacity.unlink()
        self.assertIsNone(video_device(self.env, self.drm))
        self.probe.assert_not_called()


if __name__ == '__main__':
    unittest.main()
