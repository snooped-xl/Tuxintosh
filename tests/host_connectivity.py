#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic host-side checks. Never query live radios or boot a system."""
import errno
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

source = Path(__file__).resolve().parents[1] / "scripts" / "host-connectivity.py"
spec = importlib.util.spec_from_file_location("host_links", source)
links = importlib.util.module_from_spec(spec)
spec.loader.exec_module(links)


class Fixture:
    def __init__(self):
        self.values = {
            "Devices": ["device"], "DeviceType": 2, "State": 100, "WirelessEnabled": True,
            "WirelessHardwareEnabled": True, "Mode": 2, "ActiveAccessPoint": "point",
            "Strength": 67, "Powered": True, "Connected": True,
        }

    def get(self, service, path, interface, prop):
        # Reject accidental collection of identifying data or a new property.
        if prop not in self.values:
            raise AssertionError("Unexpected property: " + prop)
        return self.values[prop]

    def children(self, path, pattern):
        if path == "/org/bluez":
            return ["/org/bluez/hci0"]
        return ["private-device"]


class TestHostConnectivity(unittest.TestCase):
    def test_snapshot(self):
        bus = Fixture()
        with patch.object(links, "network", return_value=["route none"]):
            self.assertEqual(links.snapshot(bus),
                             "wifi connected\nbluetooth on\nstrength 67\nconnected 1\nroute none\n")
            bus.values["WirelessEnabled"] = bus.values["Powered"] = False
            self.assertEqual(links.snapshot(bus), "wifi off\nbluetooth off\nconnected 0\nroute none\n")

    def test_unavailable(self):
        bus = Fixture()
        bus.values["Devices"] = None
        bus.values["Powered"] = None
        with patch.object(links, "network", side_effect=OSError(errno.EINTR, "interrupt")):
            self.assertEqual(links.snapshot(bus), "wifi unknown\nbluetooth unknown\nroute unknown\n")

    def test_modes(self):
        bus = Fixture()
        bus.values["Mode"] = 3
        self.assertEqual(links.wifi(bus), ("hotspot", None))
        bus.values["State"] = 50
        self.assertEqual(links.wifi(bus), ("connecting", None))
        bus.values["State"] = 30
        self.assertEqual(links.wifi(bus), ("disconnected", None))
        bus.values["Connected"] = None
        self.assertEqual(links.bluetooth(bus), ("on", None))

    def test_dns(self):
        with tempfile.TemporaryDirectory() as tmp:
            dns = Path(tmp) / "resolv.conf"
            dns.write_text("search private\nnameserver 127.0.0.53\nnameserver ::1\n"
                           "nameserver 192.0.2.53\nnameserver 192.0.2.53\nnameserver invalid\n")
            self.assertEqual([str(x) for x in links.dns_servers([dns])], ["127.0.0.53"])
            dns.write_text("nameserver 192.0.2.1\nnameserver 127.0.0.53\nnameserver 192.0.2.2\n")
            self.assertEqual([str(x) for x in links.dns_servers([dns])], ["127.0.0.53"])
            dns.write_text("nameserver 127.0.0.1\nnameserver 192.0.2.53\nnameserver 192.0.2.53\n")
            self.assertEqual([str(x) for x in links.dns_servers([dns])], ["192.0.2.53"])
            dns.write_text("nameserver 127.0.0.1\n")
            self.assertEqual(links.dns_servers([dns]), [])

    def test_file_replacement(self):
        with tempfile.TemporaryDirectory() as tmp:
            other = Path(tmp) / "unchanged"
            other.write_text("original")
            path = Path(tmp) / links.FILENAME
            path.symlink_to(other)
            directory = os.open(tmp, os.O_RDONLY | os.O_DIRECTORY)
            try:
                links.publish(directory, "wifi connected\n")
                links.publish(directory, "wifi off\n")
            finally:
                os.close(directory)
            self.assertEqual(other.read_text(), "original")
            self.assertFalse(path.is_symlink())
            self.assertRegex(path.read_text(), r"^updated [0-9]+\nwifi off\n$")
            self.assertEqual(sorted(x.name for x in Path(tmp).iterdir()), [links.FILENAME, "unchanged"])


if __name__ == "__main__":
    unittest.main()
