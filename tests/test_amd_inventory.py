#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check optional GPU inventory without querying live hardware."""
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
video_device = runpy.run_path(str(ROOT / 'scripts/pc-inventory.py'))['video_device']
NAME = 'AMD Radeon RX 9060 XT (RADV GFX1200)'
SUMMARY = f"""Devices:
========
GPU0:
    vendorID           = 0x1002
    deviceID           = 0x7590
    deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
    deviceName         = {NAME}
"""


class GPUInventory(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.drm = Path(temp.name)
        self.env = dict(TUX_GPU_VENDOR='amd', TUX_GPU_ICD='/usr/share/vulkan/icd.d/radeon_icd.json')
        self.add_card('renderD128')
        probe = patch('subprocess.check_output', return_value=SUMMARY)
        self.probe = probe.start()
        self.addCleanup(probe.stop)

    def add_card(self, render, vendor='0x1002'):
        device = self.drm / render / 'device'
        device.mkdir(parents=True)
        (device / 'vendor').write_text(vendor)
        (device / 'device').write_text('0x7590')
        (device / 'mem_info_vram_total').write_text(str(16304 << 20))

    def test_exact_vulkan_name_and_dedicated_mib(self):
        self.add_card('renderD129', '0x10de')
        self.assertEqual(video_device(self.env, self.drm), (NAME, 16304))
        self.assertEqual(self.probe.call_args.kwargs['env']['VK_DRIVER_FILES'], self.env['TUX_GPU_ICD'])
        self.assertNotIn('VK_DRIVER_FILES', self.env)

    def test_multiple_cards_require_unambiguous_pair(self):
        self.add_card('renderD129')
        self.assertIsNone(video_device(self.env, self.drm))
        for node in ('/dev/dri/renderD130', '/dev/dri/card0', '/tmp/renderD128'):
            self.env['TUXINTOSH_RENDER_NODE'] = node
            self.assertIsNone(video_device(self.env, self.drm))
        self.probe.assert_not_called()
        self.env['TUXINTOSH_RENDER_NODE'] = '/dev/dri/renderD128'
        self.assertEqual(video_device(self.env, self.drm), (NAME, 16304))
        self.probe.return_value = SUMMARY + SUMMARY.replace('GPU0:', 'GPU1:')
        self.assertIsNone(video_device(self.env, self.drm))

    def test_uses_capacity_of_selected_gpu(self):
        self.add_card('renderD129')
        device = self.drm / 'renderD129/device'
        (device / 'device').write_text('0x73ff')
        (device / 'mem_info_vram_total').write_text(str(8192 << 20))
        self.env['TUXINTOSH_RENDER_NODE'] = '/dev/dri/renderD129'
        name = 'AMD Radeon RX 6600 (RADV NAVI23)'
        self.probe.return_value = SUMMARY + (SUMMARY.replace('GPU0:', 'GPU1:')
                                             .replace('0x7590', '0x73ff').replace(NAME, name))
        self.assertEqual(video_device(self.env, self.drm), (name, 8192))

    def test_skip_integrated_mismatched_and_invalid_devices(self):
        for before, after in [('DISCRETE', 'INTEGRATED'), ('0x1002', '0x10de'),
                              ('0x7590', '0x1234'), (NAME, 'A' * 256), (NAME, 'A\tB')]:
            self.probe.return_value = SUMMARY.replace(before, after)
            self.assertIsNone(video_device(self.env, self.drm))

    def test_unavailable_inventory_leaves_kernel_default(self):
        for failure in (FileNotFoundError(), subprocess.TimeoutExpired('vulkaninfo', 2)):
            self.probe.side_effect = failure
            self.assertIsNone(video_device(self.env, self.drm))
        self.probe.reset_mock(side_effect=True)
        capacity = self.drm / 'renderD128/device/mem_info_vram_total'
        for size in ('0', '-1', 'invalid', str((2**22 + 1) << 20)):
            capacity.write_text(size)
            self.assertIsNone(video_device(self.env, self.drm))
        capacity.unlink()
        self.assertIsNone(video_device(self.env, self.drm))
        self.probe.assert_not_called()

    def test_nvidia_unchanged(self):
        self.probe.return_value = 'NVIDIA GeForce RTX 2070, 8192\n'
        for env in ({}, {'TUX_GPU_VENDOR': 'nvidia'}):
            self.assertEqual(video_device(env, self.drm), ('NVIDIA GeForce RTX 2070', 8192))
            self.assertEqual(self.probe.call_args.args[0][0], '/usr/bin/nvidia-smi')


if __name__ == '__main__':
    unittest.main()
