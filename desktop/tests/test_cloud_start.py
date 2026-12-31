# SPDX-License-Identifier: GPL-3.0-or-later
"""The only roots passed to selected_events are private temporary copies."""
from pathlib import Path
from tempfile import TemporaryDirectory
import os
import plistlib
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cloud_start as m


class Overlay(unittest.TestCase):
    def setUp(self):
        if not hasattr(type(self), 'source'):
            raise unittest.SkipTest("Pass the firmware System/Library path")
        work = TemporaryDirectory(dir=Path(__file__).resolve().parent)
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.lib = self.root / "System/Library"
        self.baseline = {}
        for k, pins in m._PINS.items():
            original = k + ".orig" if k == m._CACHE else k.replace("LaunchAgents/", "LaunchAgents.orig/")
            for path in (k, original):
                temp = self.lib / path
                temp.parent.mkdir(parents=True, exist_ok=True)
                temp.write_bytes((self.source / path).read_bytes())
                os.setxattr(temp, "user.idroid.fixture", b"offline\x00")
                temp.chmod(0o444)
            self.baseline[k] = m._read(self.lib / k, pins[0])[3]

    def restored(self):
        for k, pins in m._PINS.items():
            self.assertEqual(self.baseline[k], m._read(self.lib / k, pins[0])[3])
        self.assertFalse(list(self.lib.rglob(".*")))

    def token_fixture(self):
        for rel in (m._CTK_AGENT, "LaunchDaemons/com.apple.ctkd.plist"):
            target = self.lib / rel
            target.parent.mkdir(exist_ok=True)
            target.write_bytes((self.source / rel).read_bytes())
            os.setxattr(target, "user.idroid.fixture", b"agent")
            target.chmod(0o444)
        return self.lib / m._CTK_AGENT

    @mock.patch.dict(os.environ, TUX_CTK_MODE="system")
    def test_token_route(self):
        agent = self.token_fixture()
        original = m._read(agent, m._CTK_PINS[0])
        daemon = self.lib / "LaunchDaemons/com.apple.ctkd.plist"
        stamp = m._read(daemon, m._CTK_DAEMON)[3]
        for _ in range(2):
            with m.selected_events(self.root) as active:
                self.assertTrue(active)
                data, st, attrs, _ = m._read(agent, m._CTK_PINS[1])
                self.assertEqual(plistlib.loads(data), dict(plistlib.loads(original[0]), Disabled=True))
                self.assertEqual(st.st_mode, original[1].st_mode)
                self.assertEqual(attrs, original[2])
                self.assertEqual(stamp, m._read(daemon, m._CTK_DAEMON)[3])
            self.assertEqual(original[3], m._read(agent, m._CTK_PINS[0])[3])
            self.restored()

    @mock.patch.dict(os.environ, TUX_CTK_MODE="system")
    def test_missing_system_service_keeps_agent(self):
        agent = self.token_fixture()
        (self.lib / "LaunchDaemons/com.apple.ctkd.plist").unlink()
        with m.selected_events(self.root) as active:
            self.assertTrue(active)
            m._read(agent, m._CTK_PINS[0])
        self.restored()

    @mock.patch.dict(os.environ, TUX_CTK_MODE="normal")
    def test_interrupted_token_route_recovers_even_when_off(self):
        agent = self.token_fixture()
        before = m._read(agent, m._CTK_PINS[0])
        data = plistlib.dumps(dict(plistlib.loads(before[0]), Disabled=True),
                              fmt=plistlib.FMT_BINARY, sort_keys=False)
        m._stage(agent, m._CTK_PINS, before, data)
        with m.selected_events(self.root):
            self.assertEqual(before[3], m._read(agent, m._CTK_PINS[0])[3])
        self.restored()

    def test_package_selector_and_override(self):
        config = self.root / "ctkd-mode"
        with mock.patch.object(m, "__file__", str(self.root / "cloud_start.py")), mock.patch.dict(os.environ):
            os.environ.pop("TUX_CTK_MODE", None)
            self.assertEqual(m._ctkd_mode(), "normal")
            config.write_bytes(b"system\n")
            config.chmod(0o644)
            self.assertEqual(m._ctkd_mode(), "system")
            config.write_bytes(b"unavailable\n")
            self.assertEqual(m._ctkd_mode(), "unavailable")
            os.environ["TUX_CTK_MODE"] = "normal"
            self.assertEqual(m._ctkd_mode(), "normal")
            del os.environ["TUX_CTK_MODE"]
            config.write_bytes(b"unexpected\n")
            self.assertEqual(m._ctkd_mode(), "normal")

    @mock.patch.dict(os.environ, TUX_CTK_MODE="unavailable")
    def test_unsupported_token_endpoint_only(self):
        agent = self.token_fixture()
        daemon = self.lib / "LaunchDaemons/com.apple.ctkd.plist"
        original = m._read(agent, m._CTK_PINS[0])[3]
        stamp = m._read(daemon, m._CTK_DAEMON)[3]
        events = plistlib.loads(m._prepare(self.lib)[1][m._CACHE])
        job = events["LaunchDaemons"][m._CTK_PATH]
        self.assertTrue(job["MachServices"].pop(m._TOKEN_CLIENT))
        self.assertEqual(set(job["MachServices"]), {"com.apple.ctkd.slot-client", "com.apple.ctkd.slot-registry"})
        with m.selected_events(self.root) as active:
            self.assertTrue(active)
            m._read(agent, m._CTK_PINS[1])
            data = m._read(self.lib / m._CACHE, m._NO_TOKEN_CACHE)[0]
            self.assertEqual(plistlib.loads(data), events)
            self.assertEqual(plistlib.loads(m._read(daemon, m._CTK_DAEMON_PINS[1])[0]), job)
        self.assertEqual(stamp, m._read(daemon, m._CTK_DAEMON)[3])
        self.assertEqual(original, m._read(agent, m._CTK_PINS[0])[3])
        self.restored()

    @mock.patch.dict(os.environ, TUX_CTK_MODE="normal")
    def test_interrupted_unavailable_cache_restores_in_normal_mode(self):
        agent = self.token_fixture()
        current, new = m._prepare(self.lib)
        cache = self.lib / m._CACHE
        pins = (m._PINS[m._CACHE][0], m._NO_TOKEN_CACHE)
        daemon = self.lib / m._CTK_JOB
        before = m._read(daemon, m._CTK_DAEMON)
        output, job = m._without_token_client(new[m._CACHE], before[0])
        m._stage(cache, pins, current[m._CACHE], output)
        m._stage(daemon, m._CTK_DAEMON_PINS, before, job)
        with m.selected_events(self.root) as active:
            self.assertTrue(active)
            m._read(cache, m._PINS[m._CACHE][1])
            m._read(agent, m._CTK_PINS[0])
            self.assertEqual(before[3], m._read(daemon, m._CTK_DAEMON)[3])
        self.restored()

    @mock.patch.dict(os.environ, TUX_CTK_MODE="unavailable")
    def test_unknown_daemon_leaves_registration_unchanged(self):
        agent = self.token_fixture()
        daemon = self.lib / "LaunchDaemons/com.apple.ctkd.plist"
        daemon.chmod(0o600)
        daemon.write_bytes(b"other firmware")
        with m.selected_events(self.root) as active:
            self.assertTrue(active)
            m._read(self.lib / m._CACHE, m._PINS[m._CACHE][1])
            m._read(agent, m._CTK_PINS[0])
        self.restored()

    @mock.patch.dict(os.environ, TUX_CTK_MODE="system")
    def test_unknown_token_agent_is_untouched(self):
        agent = self.token_fixture()
        agent.chmod(0o600)
        agent.write_bytes(b"different firmware")
        before = agent.stat()
        with m.selected_events(self.root) as active:
            self.assertTrue(active)
            self.assertEqual(agent.read_bytes(), b"different firmware")
        self.assertEqual(agent.stat().st_ino, before.st_ino)
        self.restored()

    def test_active_then_original(self):
        with m.selected_events(self.root) as ok:
            self.assertTrue(ok)
            for k, pins in m._PINS.items():
                _, st, attrs, _ = m._read(self.lib / k, pins[1])
                self.assertEqual(st.st_mode & 0o777, 0o444)
                self.assertEqual(attrs["user.idroid.fixture"], b"offline\x00")
        self.restored()

    def test_immutable_stock_link_only(self):
        name="com.apple.iCloudUserNotifications.plist"
        os.link(self.lib/"LaunchAgents.orig"/name,self.lib/"stock-copy")
        with m.selected_events(self.root) as ok:
            self.assertTrue(ok)
        self.restored()
        os.link(self.lib/"LaunchAgents"/name,self.lib/"active-copy")
        with m.selected_events(self.root) as ok:
            self.assertFalse(ok)
        self.assertTrue((self.lib/"active-copy").samefile(self.lib/"LaunchAgents"/name))
        (self.lib/"active-copy").unlink()
        self.restored()

    def test_callback_exception(self):
        with self.assertRaises(KeyError):
            with m.selected_events(self.root) as ok:
                self.assertTrue(ok)
                raise KeyError()
        self.restored()

    def test_external_change(self):
        victim = self.lib / m._CACHE
        with self.assertRaises(RuntimeError):
            with m.selected_events(self.root) as ok:
                self.assertTrue(ok)
                victim.chmod(0o644)
                victim.write_bytes(b"external")
        self.assertEqual(victim.read_bytes(), b"external")
        self.assertEqual(1, len(list(victim.parent.glob(".tux-events-v1-*"))))
        for k, pins in m._PINS.items():
            if k != m._CACHE:
                self.assertEqual(self.baseline[k], m._read(self.lib / k, pins[0])[3])

    def test_external_deletion(self):
        victim = self.lib / m._CACHE
        with self.assertRaises(RuntimeError):
            with m.selected_events(self.root) as ok:
                self.assertTrue(ok)
                victim.unlink()
        self.assertFalse(victim.exists())
        self.assertEqual(1, len(list(victim.parent.glob(".tux-events-v1-*"))))

    def test_external_replacement_same_bytes(self):
        victim = self.lib / m._CACHE
        with self.assertRaises(RuntimeError):
            with m.selected_events(self.root) as ok:
                self.assertTrue(ok)
                repl = self.lib / "different"
                repl.write_bytes(victim.read_bytes())
                repl.chmod(0o444)
                inode = repl.stat().st_ino
                repl.replace(victim)
        self.assertEqual(victim.stat().st_ino, inode)
        self.assertEqual(1, len(list(victim.parent.glob(".tux-events-v1-*"))))

    def test_mismatch(self):
        p = self.lib / m._CACHE
        p.chmod(0o644)
        p.write_bytes(b"changed")
        with m.selected_events(self.root) as ok:
            self.assertFalse(ok)
        self.assertEqual(p.read_bytes(), b"changed")
        self.assertFalse(list(self.lib.rglob(".*")))

    def test_next_boot_recovery(self):
        current, new = m._prepare(self.lib)
        k = next(iter(new))
        m._stage(self.lib / k, m._PINS[k], current[k], new[k])
        with m.selected_events(self.root) as ok:
            self.assertTrue(ok)
        self.restored()

    def test_partial_swap(self):
        count = 0
        real = m._move
        def fail(src, dst):
            nonlocal count
            count += 1
            if count == 6:
                raise OSError("simulated i/o fault")
            real(src, dst)
        with mock.patch.object(m, "_move", fail):
            with m.selected_events(self.root) as ok:
                self.assertFalse(ok)
        self.restored()


if __name__ == "__main__":
    Overlay.source = Path(sys.argv[1])
    unittest.main(argv=["test_cloud_start"],verbosity=2)
