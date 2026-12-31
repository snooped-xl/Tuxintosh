# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the launch environment with fake tray and sink acknowledgements."""
import io
import os
from pathlib import Path
import runpy
import select
import subprocess
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]


class PlaybackLaunch(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.enterContext(mock.patch.dict(os.environ, {"XDG_RUNTIME_DIR": str(root)}, clear=True))
        self.env = {"HOME": str(root), "PULSE_SOURCE": "user-microphone"}
        service = runpy.run_path(str(HERE / "app-services.py"))["Services"](root, None, None)
        self.service = service
        self.box = service.box
        self.box.mkdir(mode=0o700, parents=True)
        (self.box / "active").touch(mode=0o600)
        os.mkfifo(self.box / "tray-events", 0o600)
        os.mkfifo(self.box / "playback", 0o600)
        fd = os.open(self.box / "playback", os.O_RDONLY | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        self.marker = self.box / "playback-ready"

        # No workers, host sockets, hardware or user configuration.
        service.workers = ()
        self.tray = object()
        service.tray.process = SimpleNamespace(stdout=self.tray)
        self.enterContext(mock.patch.object(Path, "is_socket", lambda p: p == root / "pipewire-0"))
        self.enterContext(mock.patch.object(Path, "is_file", return_value=True))
        self.enterContext(mock.patch.object(Path, "exists", return_value=False))
        read, self.write = os.pipe()
        self.addCleanup(os.close, self.write)
        stream = self.enterContext(os.fdopen(read, "rb"))
        self.spawn = self.enterContext(mock.patch.object(subprocess, "Popen"))
        self.spawn.return_value = SimpleNamespace(
            stdin=io.BytesIO(), stdout=stream, poll=lambda: None, wait=lambda timeout: 0)
        self.addCleanup(service.close)

        self.clock = 1.0
        self.on_wait = lambda: None
        self.waits = []
        poll = select.select

        def simulated(readers, writers, errors, timeout):
            if readers == [self.tray]:
                self.on_wait()
            else:
                self.waits.append(timeout)
                if poll(readers, [], [], 0)[0]:
                    return readers, [], []
            self.clock += timeout
            return [], [], []

        self.enterContext(mock.patch.object(time, "monotonic", lambda: self.clock))
        self.enterContext(mock.patch.object(select, "select", simulated))

    def ready(self):
        self.marker.touch(mode=0o600)
        self.marker.write_bytes(b"v1\n")

    def acknowledge(self):
        os.write(self.write, b"1")

    def prepare(self, native=True):
        self.service.prepare(SimpleNamespace(), self.env, native=native)
        self.assertLessEqual(sum(self.waits), 0.18)
        self.assertEqual(self.env["PULSE_SOURCE"], "user-microphone")
        self.assertNotIn("PULSE_SINK", os.environ)
        self.assertNotIn("PULSE_SOURCE", os.environ)
        if self.spawn.called:
            self.spawn.assert_called_once()
            cmd = self.spawn.call_args.args[0]
            self.assertEqual(cmd[:2], [HERE / "playback-pw", self.service.playback.name])

    def test_ack_during_tray_wait(self):
        self.ready()
        self.on_wait = self.acknowledge
        self.prepare()
        self.assertEqual(self.env.get("PULSE_SINK"), self.service.playback.name)
        rule = Path(self.env["PIPEWIRE_CONFIG_NAME"]).parent / "client.conf.d/99-playback.conf"
        text = rule.read_text()
        self.assertIn("Stream/Output/Audio", text)
        self.assertNotIn("Stream/Input", text)
        self.assertIn("target.object = null", text)

    def test_late_marker_flatpak(self):
        self.on_wait = self.ready
        self.acknowledge()
        self.prepare(native=False)
        self.assertEqual(self.env.get("PULSE_SINK"), self.service.playback.name)
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)

    def test_lost_reader_preserves_direct_output(self):
        self.ready()
        self.acknowledge()
        self.on_wait = self.marker.unlink
        self.prepare()
        self.assertNotIn("PULSE_SINK", self.env)
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)

    def test_user_targets_win(self):
        self.ready()
        self.acknowledge()
        self.env.update(PULSE_SINK="explicit", PIPEWIRE_PROPS='{ target.object = "chosen" }')
        self.prepare()
        self.assertEqual(self.env["PULSE_SINK"], "explicit")
        self.assertIn('target.object = "chosen"', self.env["PIPEWIRE_PROPS"])
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)

    def test_remote_server_and_custom_config(self):
        self.ready()
        self.on_wait = self.acknowledge
        self.env.update(PULSE_SERVER="tcp:remote.invalid", PIPEWIRE_CONFIG_NAME="custom.conf")
        self.prepare()
        self.assertNotIn("PULSE_SINK", self.env)
        self.assertEqual(self.env["PIPEWIRE_CONFIG_NAME"], "custom.conf")

    def test_tray_already_ready(self):
        self.ready()
        self.acknowledge()
        self.service.tray.ready = True
        self.prepare()
        self.assertEqual(self.env.get("PULSE_SINK"), self.service.playback.name)

    def test_services_closed_during_startup(self):
        self.ready()
        self.acknowledge()
        self.on_wait = self.service.close
        self.prepare()
        self.assertNotIn("PULSE_SINK", self.env)
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)

    def test_no_ack_falls_back(self):
        self.ready()
        self.prepare()
        self.assertNotIn("PULSE_SINK", self.env)
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)

    def test_no_marker_does_not_start_worker(self):
        self.prepare()
        self.spawn.assert_not_called()
        self.assertNotIn("PULSE_SINK", self.env)
        self.assertNotIn("PIPEWIRE_CONFIG_NAME", self.env)


if __name__ == "__main__":
    unittest.main()
